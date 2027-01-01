#include "RenderGraphInternal.h"
#include "Graph/RenderSetupRecorder.h"
#include "Core/Assert.h"
#include "Core/Diagnostics/JsonWriter.h"
#include "Core/Log.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <fstream>
#include <new>
#include <span>
#include <sstream>

namespace RVX
{
    namespace
    {
        std::atomic<uint64> s_nextRenderGraphIdentity{1};

        uint64 AllocateRenderGraphIdentity()
        {
            uint64 identity = s_nextRenderGraphIdentity.fetch_add(1, std::memory_order_relaxed);
            while (identity == 0)
            {
                identity = s_nextRenderGraphIdentity.fetch_add(1, std::memory_order_relaxed);
            }
            return identity;
        }

        uint64 AdvanceRecordingGeneration(uint64 generation)
        {
            ++generation;
            return generation == 0 ? 1 : generation;
        }

        bool HasCurrentHandleProvenance(uint64 graphIdentity,
                                        uint64 recordingGeneration,
                                        uint64 expectedGraphIdentity,
                                        uint64 expectedRecordingGeneration)
        {
            return graphIdentity != 0 &&
                recordingGeneration != 0 &&
                graphIdentity == expectedGraphIdentity &&
                recordingGeneration == expectedRecordingGeneration;
        }

        bool CanMutateDefinition(
            const RenderGraphImpl& graph,
            const char* operation)
        {
            if (graph.runtimeState == RenderGraphRuntimeState::Recording)
                return true;

            RVX_CORE_ERROR(
                "RenderGraph definition is immutable after compilation; rejected {}",
                operation ? operation : "mutation");
            return false;
        }

        bool IsValidImportedResourceClass(
            RGImportedResourceClass resourceClass) noexcept
        {
            switch (resourceClass)
            {
                case RGImportedResourceClass::External:
                case RGImportedResourceClass::Persistent:
                case RGImportedResourceClass::History:
                    return true;
                default:
                    return false;
            }
        }

        bool IsValidImportedResourceMetadata(
            const RGImportedResourceMetadata& metadata,
            const char* resourceKind) noexcept
        {
            if (IsValidImportedResourceClass(metadata.resourceClass))
                return true;

            RVX_CORE_ERROR(
                "RenderGraph rejected {} import with an invalid lifetime class",
                resourceKind != nullptr ? resourceKind : "resource");
            return false;
        }

        using Diagnostics::JsonBool;
        using Diagnostics::JsonString;

        GPUQueueDomain GetPhysicalDomain(
            const RHICapabilities* capabilities,
            RenderGraphPassType passType,
            RenderGraphQueueAffinity queueAffinity,
            RenderGraph::QueueExecutionMode executionMode)
        {
            GPUQueueDomain domain = GPUQueueDomain::Graphics;
            if (executionMode == RenderGraph::QueueExecutionMode::GraphicsOnly)
            {
                return domain;
            }

            if (queueAffinity == RenderGraphQueueAffinity::Graphics ||
                !IsRenderGraphQueueAffinityCompatible(passType, queueAffinity))
            {
                return domain;
            }

            if (capabilities)
            {
                if (!capabilities->supportsQueueSubmissionPlan)
                {
                    return GPUQueueDomain::Graphics;
                }
                if ((queueAffinity == RenderGraphQueueAffinity::Compute ||
                     (queueAffinity == RenderGraphQueueAffinity::Default &&
                      passType == RenderGraphPassType::Compute)) &&
                    capabilities->supportsAsyncCompute)
                {
                    TryGetGPUQueueDomain(
                        capabilities->queueTopology,
                        RHICommandQueueType::Compute,
                        domain);
                }
                else if (queueAffinity == RenderGraphQueueAffinity::Copy ||
                         (queueAffinity == RenderGraphQueueAffinity::Default &&
                          passType == RenderGraphPassType::Copy))
                {
                    TryGetGPUQueueDomain(
                        capabilities->queueTopology,
                        RHICommandQueueType::Copy,
                        domain);
                }
            }
            return domain;
        }

        RenderGraph::DiagnosticExecutionQueue GetPlannedExecutionQueue(
            GPUQueueDomain domain)
        {
            switch (domain)
            {
                case GPUQueueDomain::Compute:
                    return RenderGraph::DiagnosticExecutionQueue::Compute;
                case GPUQueueDomain::Copy:
                    return RenderGraph::DiagnosticExecutionQueue::Copy;
                case GPUQueueDomain::Graphics:
                default:
                    return RenderGraph::DiagnosticExecutionQueue::Graphics;
            }
        }

        RHIShaderStage GetDefaultShaderStages(RenderGraphPassType passType)
        {
            switch (passType)
            {
                case RenderGraphPassType::Compute: return RHIShaderStage::Compute;
                case RenderGraphPassType::RayTracing: return RHIShaderStage::AllRayTracing;
                case RenderGraphPassType::Copy: return RHIShaderStage::None;
                case RenderGraphPassType::Graphics:
                default: return RHIShaderStage::AllGraphics;
            }
        }

        RGAccessDesc ToLogicalAccess(
            const RHIAccessSnapshot& access,
            RHIShaderStage shaderStages,
            RHIDiscardIntent discardIntent = RHIDiscardIntent::Preserve)
        {
            RGAccessDesc logical;
            logical.executionScope = access.executionScope;
            logical.memoryAccess = access.memoryAccess;
            logical.layout = access.layout;
            logical.shaderStages = shaderStages;
            logical.discardIntent = discardIntent;
            return logical;
        }

        RHIAccessSnapshot ToPhysicalAccess(
            const RGAccessDesc& access,
            GPUQueueDomain domain)
        {
            RHIAccessSnapshot physical;
            physical.executionScope = access.executionScope;
            physical.memoryAccess = access.memoryAccess;
            physical.layout = access.layout;
            physical.domain = domain;
            physical.contentValidity = RHIContentValidity::Valid;
            return physical;
        }

        RenderGraph::DiagnosticResourceType ToDiagnosticResourceType(ResourceType type)
        {
            return type == ResourceType::Texture
                       ? RenderGraph::DiagnosticResourceType::Texture
                       : RenderGraph::DiagnosticResourceType::Buffer;
        }

        RenderGraph::DiagnosticAccessType ToDiagnosticAccessType(RGAccessType access)
        {
            switch (access)
            {
                case RGAccessType::Write:
                    return RenderGraph::DiagnosticAccessType::Write;
                case RGAccessType::ReadWrite:
                    return RenderGraph::DiagnosticAccessType::ReadWrite;
                case RGAccessType::Read:
                default:
                    return RenderGraph::DiagnosticAccessType::Read;
            }
        }

        const char* ToDiagnosticString(RenderGraphPassType type)
        {
            switch (type)
            {
                case RenderGraphPassType::Graphics:
                    return "Graphics";
                case RenderGraphPassType::Compute:
                    return "Compute";
                case RenderGraphPassType::RayTracing:
                    return "RayTracing";
                case RenderGraphPassType::Copy:
                    return "Copy";
                default:
                    return "Unknown";
            }
        }

        const char* ToDiagnosticString(RenderGraph::DiagnosticResourceType type)
        {
            return type == RenderGraph::DiagnosticResourceType::Texture ? "Texture" : "Buffer";
        }

        const char* ToDiagnosticString(RGImportedResourceClass resourceClass)
        {
            switch (resourceClass)
            {
                case RGImportedResourceClass::External:
                    return "External";
                case RGImportedResourceClass::Persistent:
                    return "Persistent";
                case RGImportedResourceClass::History:
                    return "History";
                default:
                    return "Unknown";
            }
        }

        const char* ToDiagnosticString(RenderGraph::DiagnosticAccessType access)
        {
            switch (access)
            {
                case RenderGraph::DiagnosticAccessType::Write:
                    return "Write";
                case RenderGraph::DiagnosticAccessType::ReadWrite:
                    return "ReadWrite";
                case RenderGraph::DiagnosticAccessType::Read:
                default:
                    return "Read";
            }
        }

        const char* ToDiagnosticString(RenderGraph::DiagnosticExecutionQueue queue)
        {
            switch (queue)
            {
                case RenderGraph::DiagnosticExecutionQueue::Graphics:
                    return "Graphics";
                case RenderGraph::DiagnosticExecutionQueue::Compute:
                    return "Compute";
                case RenderGraph::DiagnosticExecutionQueue::Copy:
                    return "Copy";
                case RenderGraph::DiagnosticExecutionQueue::Unknown:
                default:
                    return "Unknown";
            }
        }

        const char* ToDiagnosticString(RenderGraph::DiagnosticSyncReason reason)
        {
            switch (reason)
            {
                case RenderGraph::DiagnosticSyncReason::FinalQueueJoin:
                    return "FinalQueueJoin";
                case RenderGraph::DiagnosticSyncReason::CrossQueueDependency:
                default:
                    return "CrossQueueDependency";
            }
        }

        const char* ToDiagnosticString(RenderGraph::AsyncComputeFallbackReason reason)
        {
            switch (reason)
            {
                case RenderGraph::AsyncComputeFallbackReason::None:
                    return "None";
                case RenderGraph::AsyncComputeFallbackReason::GraphNotCompiled:
                    return "GraphNotCompiled";
                case RenderGraph::AsyncComputeFallbackReason::AsyncPlanningDisabled:
                    return "AsyncPlanningDisabled";
                case RenderGraph::AsyncComputeFallbackReason::BackendUnsupported:
                    return "BackendUnsupported";
                case RenderGraph::AsyncComputeFallbackReason::QueueFenceSignalUnsupported:
                    return "QueueFenceSignalUnsupported";
                case RenderGraph::AsyncComputeFallbackReason::QueueFenceWaitUnsupported:
                    return "QueueFenceWaitUnsupported";
                case RenderGraph::AsyncComputeFallbackReason::MissingComputeContext:
                    return "MissingComputeContext";
                case RenderGraph::AsyncComputeFallbackReason::MissingFence:
                    return "MissingFence";
                case RenderGraph::AsyncComputeFallbackReason::NoEligibleComputePasses:
                    return "NoEligibleComputePasses";
                default:
                    return "Unknown";
            }
        }

        void WriteOptionalIndex(std::ostringstream& ss, uint32 value)
        {
            if (value == RVX_INVALID_INDEX)
            {
                ss << "null";
            }
            else
            {
                ss << value;
            }
        }

        void WriteIndexArray(std::ostringstream& ss, const std::vector<uint32>& values)
        {
            ss << "[";
            for (size_t i = 0; i < values.size(); ++i)
            {
                if (i > 0)
                {
                    ss << ", ";
                }
                ss << values[i];
            }
            ss << "]";
        }

        std::string FormatPassIndexList(const std::vector<uint32>& values)
        {
            std::ostringstream ss;
            ss << "[";
            for (size_t i = 0; i < values.size(); ++i)
            {
                if (i > 0)
                {
                    ss << ",";
                }
                ss << values[i];
            }
            ss << "]";
            return ss.str();
        }

        std::vector<RenderGraph::PassDiagnostic> BuildPassDiagnostics(const RenderGraphImpl& graph)
        {
            std::vector<RenderGraph::PassDiagnostic> passDiagnostics;
            passDiagnostics.reserve(graph.passes.size());
            for (uint32 passIndex = 0; passIndex < graph.passes.size(); ++passIndex)
            {
                const Pass& pass = graph.passes[passIndex];
                RenderGraph::PassDiagnostic passDiagnostic;
                passDiagnostic.index = passIndex;
                passDiagnostic.name = pass.name;
                passDiagnostic.type = pass.type;
                passDiagnostic.queueAffinity = pass.queueAffinity;
                passDiagnostic.culled = pass.culled;
                passDiagnostic.plannedExecutionQueue = pass.plannedExecutionQueue;
                passDiagnostic.executedLastRun = pass.executedLastRun;
                passDiagnostic.semanticExecutionSucceededLastRun =
                    pass.semanticExecutionSucceededLastRun;
                passDiagnostic.semanticExecutionDiagnostic =
                    pass.semanticExecutionDiagnostic;
                passDiagnostic.executionQueue = pass.lastExecutionQueue;
                passDiagnostic.executionSerial = pass.lastExecutionSerial;
                passDiagnostic.cpuDurationNanoseconds = pass.lastCpuDurationNanoseconds;
                passDiagnostic.textureBarrierCount = static_cast<uint32>(pass.textureBarriers.size());
                passDiagnostic.bufferBarrierCount = static_cast<uint32>(pass.bufferBarriers.size());
                passDiagnostic.aliasingBarrierCount = static_cast<uint32>(pass.aliasingBarriers.size());
                if (passIndex < graph.passDependencies.size())
                {
                    passDiagnostic.dependencies = graph.passDependencies[passIndex];
                }
                if (passIndex < graph.passDependents.size())
                {
                    passDiagnostic.dependents = graph.passDependents[passIndex];
                }
                passDiagnostic.usages.reserve(pass.usages.size());

                for (const ResourceUsage& usage : pass.usages)
                {
                    RenderGraph::ResourceUsageDiagnostic usageDiagnostic;
                    usageDiagnostic.type = ToDiagnosticResourceType(usage.type);
                    usageDiagnostic.access = ToDiagnosticAccessType(usage.access);
                    usageDiagnostic.resourceIndex = usage.index;
                    usageDiagnostic.desiredState = usage.desiredState;
                    usageDiagnostic.desiredAccess = usage.desiredAccess;
                    usageDiagnostic.stages = usage.stages;
                    usageDiagnostic.hasSubresourceRange = usage.hasSubresourceRange;
                    usageDiagnostic.subresourceRange = usage.subresourceRange;
                    usageDiagnostic.hasRange = usage.hasRange;
                    usageDiagnostic.offset = usage.offset;
                    usageDiagnostic.size = usage.size;
                    passDiagnostic.usages.push_back(usageDiagnostic);
                }

                passDiagnostics.push_back(std::move(passDiagnostic));
            }
            return passDiagnostics;
        }

        RenderGraph::SubmissionPlan BuildSubmissionPlan(const RenderGraphImpl& graph)
        {
            // Planning needs only scheduling data. Do not materialize pass
            // names, resource usages or reverse edges for this path.
            const auto& passes = graph.passes;
            const auto& executionOrder = graph.executionOrder;
            if (executionOrder.empty())
                return {};

            const auto dependencies = [&graph](uint32 index) -> std::span<const uint32>
            {
                if (index >= graph.passDependencies.size())
                    return {};
                return graph.passDependencies[index];
            };
            RenderGraph::SubmissionPlan plan;
            // Count first. A compiled pass appears once in execution order.
            // The same per-level table becomes a batch index after allocation.
            constexpr size_t queueKinds =
                static_cast<size_t>(RenderGraph::DiagnosticExecutionQueue::Copy) + 1;
            using QueueSlots = std::array<uint32, queueKinds>;
            std::vector<QueueSlots> levels;
            levels.reserve(executionOrder.size());
            std::vector<uint32> passLevels(passes.size(), RVX_INVALID_INDEX);
            size_t batchCount = 0;
            for (uint32 passIndex : executionOrder)
            {
                if (passIndex >= passes.size() || passes[passIndex].culled)
                    continue;

                uint32 level = 0;
                for (uint32 predecessor : dependencies(passIndex))
                {
                    if (predecessor < passLevels.size() && passLevels[predecessor] != RVX_INVALID_INDEX)
                        level = std::max(level, passLevels[predecessor] + 1u);
                }
                passLevels[passIndex] = level;
                if (levels.size() <= level)
                    levels.resize(static_cast<size_t>(level) + 1);
                const size_t queue = static_cast<size_t>(passes[passIndex].plannedExecutionQueue);
                if (queue >= queueKinds)
                    return {};
                if (levels[level][queue]++ == 0)
                    ++batchCount;
            }

            // Emit in the previous stable order: dependency level, then queue.
            // Reserve one extra slot for a possible terminal Graphics join.
            plan.queueBatches.reserve(batchCount + 1u);
            for (uint32 level = 0; level < levels.size(); ++level)
            {
                uint32 queueCount = 0;
                for (size_t queue = 0; queue < queueKinds; ++queue)
                {
                    uint32& slot = levels[level][queue];
                    if (slot == 0)
                        continue;
                    auto& batch = plan.queueBatches.emplace_back();
                    batch.batchIndex = static_cast<uint32>(plan.queueBatches.size() - 1);
                    batch.dependencyLevel = level;
                    batch.queue = static_cast<RenderGraph::DiagnosticExecutionQueue>(queue);
                    batch.passIndices.reserve(slot);
                    slot = batch.batchIndex;
                    ++queueCount;
                    if (batch.queue == RenderGraph::DiagnosticExecutionQueue::Compute)
                        ++plan.computeBatchCount;
                    else if (batch.queue == RenderGraph::DiagnosticExecutionQueue::Copy)
                        ++plan.copyBatchCount;
                }
                if (queueCount > 1)
                    ++plan.asyncOverlapCandidateLevelCount;
            }
            const uint32 maxPlannedDependencyLevel =
                levels.empty() ? 0u : static_cast<uint32>(levels.size() - 1);

            // Fill each batch in the compiler's original execution order.
            std::vector<uint32> plannedBatchIndexByPass(passes.size(), RVX_INVALID_INDEX);
            for (uint32 passIndex : executionOrder)
            {
                if (passIndex >= passLevels.size() || passLevels[passIndex] == RVX_INVALID_INDEX)
                    continue;
                const size_t queue = static_cast<size_t>(passes[passIndex].plannedExecutionQueue);
                const uint32 batchIndex = levels[passLevels[passIndex]][queue];
                plan.queueBatches[batchIndex].passIndices.push_back(passIndex);
                plannedBatchIndexByPass[passIndex] = batchIndex;
            }

            const auto addPrerequisite =
                [&plan](uint32 sourceBatchIndex,
                        uint32 targetBatchIndex,
                        RenderGraph::DiagnosticSyncReason reason,
                        uint32 sourcePassIndex,
                        uint32 targetPassIndex)
            {
                if (sourceBatchIndex == targetBatchIndex ||
                    sourceBatchIndex >= plan.queueBatches.size() ||
                    targetBatchIndex >= plan.queueBatches.size())
                {
                    return;
                }
                RenderGraph::PlannedQueueBatchDiagnostic& targetBatch =
                    plan.queueBatches[targetBatchIndex];
                if (std::find(
                        targetBatch.prerequisiteBatchIndices.begin(),
                        targetBatch.prerequisiteBatchIndices.end(),
                        sourceBatchIndex) ==
                    targetBatch.prerequisiteBatchIndices.end())
                {
                    targetBatch.prerequisiteBatchIndices.push_back(
                        sourceBatchIndex);
                }

                const RenderGraph::PlannedQueueBatchDiagnostic& sourceBatch =
                    plan.queueBatches[sourceBatchIndex];
                if (sourceBatch.queue == targetBatch.queue)
                {
                    return;
                }
                auto syncIt = std::find_if(
                    plan.queueSyncs.begin(),
                    plan.queueSyncs.end(),
                    [&](const RenderGraph::PlannedQueueSyncDiagnostic& sync)
                    {
                        return sync.sourceBatchIndex == sourceBatchIndex &&
                               sync.targetBatchIndex == targetBatchIndex;
                    });
                uint32 syncIndex = RVX_INVALID_INDEX;
                if (syncIt == plan.queueSyncs.end())
                {
                    RenderGraph::PlannedQueueSyncDiagnostic sync;
                    sync.syncIndex = static_cast<uint32>(plan.queueSyncs.size());
                    sync.sourceBatchIndex = sourceBatchIndex;
                    sync.targetBatchIndex = targetBatchIndex;
                    sync.sourceQueue = sourceBatch.queue;
                    sync.targetQueue = targetBatch.queue;
                    sync.reason = reason;
                    sync.sourcePassIndex = sourcePassIndex;
                    sync.targetPassIndex = targetPassIndex;
                    syncIndex = sync.syncIndex;
                    plan.queueSyncs.push_back(sync);
                }
                else
                {
                    syncIndex = syncIt->syncIndex;
                }
                if (std::find(
                        targetBatch.prerequisiteSyncIndices.begin(),
                        targetBatch.prerequisiteSyncIndices.end(),
                        syncIndex) == targetBatch.prerequisiteSyncIndices.end())
                {
                    targetBatch.prerequisiteSyncIndices.push_back(syncIndex);
                }
            };

            for (RenderGraph::PlannedQueueBatchDiagnostic& targetBatch : plan.queueBatches)
            {
                for (uint32 targetPassIndex : targetBatch.passIndices)
                {
                    if (targetPassIndex >= passes.size())
                        continue;

                    for (uint32 sourcePassIndex : dependencies(targetPassIndex))
                    {
                        if (sourcePassIndex >= passes.size() ||
                            sourcePassIndex >= plannedBatchIndexByPass.size())
                        {
                            continue;
                        }

                        const uint32 sourceBatchIndex = plannedBatchIndexByPass[sourcePassIndex];
                        if (sourceBatchIndex == RVX_INVALID_INDEX ||
                            sourceBatchIndex == targetBatch.batchIndex ||
                            sourceBatchIndex >= plan.queueBatches.size())
                        {
                            continue;
                        }

                        addPrerequisite(
                            sourceBatchIndex,
                            targetBatch.batchIndex,
                            RenderGraph::DiagnosticSyncReason::CrossQueueDependency,
                            sourcePassIndex,
                            targetPassIndex);
                    }
                }
            }

            // Preserve submission order between independent batches targeting
            // the same native queue without manufacturing a GPU semaphore.
            std::array<uint32, 4> previousBatchByQueue = {
                RVX_INVALID_INDEX,
                RVX_INVALID_INDEX,
                RVX_INVALID_INDEX,
                RVX_INVALID_INDEX};
            for (uint32 batchIndex = 0;
                 batchIndex < static_cast<uint32>(plan.queueBatches.size());
                 ++batchIndex)
            {
                const uint32 queueIndex = static_cast<uint32>(
                    plan.queueBatches[batchIndex].queue);
                if (queueIndex < previousBatchByQueue.size() &&
                    previousBatchByQueue[queueIndex] != RVX_INVALID_INDEX)
                {
                    addPrerequisite(previousBatchByQueue[queueIndex],
                                    batchIndex,
                                    RenderGraph::DiagnosticSyncReason::CrossQueueDependency,
                                    RVX_INVALID_INDEX,
                                    RVX_INVALID_INDEX);
                }
                if (queueIndex < previousBatchByQueue.size())
                {
                    previousBatchByQueue[queueIndex] = batchIndex;
                }
            }

            if (!plan.queueBatches.empty())
            {
                const bool graphicsOnly = std::all_of(
                    plan.queueBatches.begin(),
                    plan.queueBatches.end(),
                    [](const RenderGraph::PlannedQueueBatchDiagnostic& batch)
                    {
                        return batch.queue ==
                            RenderGraph::DiagnosticExecutionQueue::Graphics;
                    });
                if (graphicsOnly)
                {
                    plan.terminalGraphicsBatchIndex =
                        static_cast<uint32>(plan.queueBatches.size() - 1u);
                    plan.queueBatchCount =
                        static_cast<uint32>(plan.queueBatches.size());
                    plan.dependencyLevelCount = maxPlannedDependencyLevel + 1u;
                    plan.queueSyncCount =
                        static_cast<uint32>(plan.queueSyncs.size());
                    for (const RenderGraph::PlannedQueueSyncDiagnostic& sync :
                         plan.queueSyncs)
                    {
                        if (sync.reason == RenderGraph::DiagnosticSyncReason::CrossQueueDependency)
                        {
                            ++plan.crossQueueSyncCount;
                        }
                    }
                    return plan;
                }

                std::vector<uint8> hasDependent(plan.queueBatches.size(), 0);
                for (const RenderGraph::PlannedQueueBatchDiagnostic& batch :
                     plan.queueBatches)
                {
                    for (uint32 prerequisite : batch.prerequisiteBatchIndices)
                    {
                        if (prerequisite < hasDependent.size())
                        {
                            hasDependent[prerequisite] = 1;
                        }
                    }
                }

                RenderGraph::PlannedQueueBatchDiagnostic terminal;
                terminal.batchIndex = static_cast<uint32>(plan.queueBatches.size());
                terminal.dependencyLevel = maxPlannedDependencyLevel + 1u;
                terminal.queue = RenderGraph::DiagnosticExecutionQueue::Graphics;
                terminal.syntheticTerminal = true;
                plan.queueBatches.push_back(std::move(terminal));
                plan.terminalGraphicsBatchIndex =
                    static_cast<uint32>(plan.queueBatches.size() - 1u);

                for (uint32 batchIndex = 0;
                     batchIndex < static_cast<uint32>(hasDependent.size());
                     ++batchIndex)
                {
                    if (hasDependent[batchIndex] != 0)
                        continue;
                    const auto& source = plan.queueBatches[batchIndex];
                    const uint32 sourcePassIndex = source.passIndices.empty()
                        ? RVX_INVALID_INDEX
                        : source.passIndices.back();
                    addPrerequisite(
                        batchIndex,
                        plan.terminalGraphicsBatchIndex,
                        RenderGraph::DiagnosticSyncReason::FinalQueueJoin,
                        sourcePassIndex,
                        RVX_INVALID_INDEX);
                }
            }

            plan.queueBatchCount = static_cast<uint32>(plan.queueBatches.size());
            plan.dependencyLevelCount = plan.queueBatches.empty()
                ? 0u
                : maxPlannedDependencyLevel + 2u;
            plan.queueSyncCount = static_cast<uint32>(plan.queueSyncs.size());
            for (const RenderGraph::PlannedQueueSyncDiagnostic& sync : plan.queueSyncs)
            {
                if (sync.reason == RenderGraph::DiagnosticSyncReason::CrossQueueDependency)
                {
                    plan.crossQueueSyncCount++;
                }
            }
            return plan;
        }

        RenderGraph::SubmissionPlan AddInitialQueueReleaseBatches(
            const RenderGraphImpl& graph,
            RenderGraph::SubmissionPlan plan)
        {
            std::vector<const InitialQueueReleaseBatch*> releases;
            for (const InitialQueueReleaseBatch& release :
                 graph.initialQueueReleaseBatches)
            {
                if (release.queue !=
                        RenderGraph::DiagnosticExecutionQueue::Unknown &&
                    (!release.textureBarriers.empty() ||
                     !release.bufferBarriers.empty()))
                {
                    releases.push_back(&release);
                }
            }
            if (releases.empty())
            {
                return plan;
            }
            std::sort(
                releases.begin(),
                releases.end(),
                [](const InitialQueueReleaseBatch* left,
                   const InitialQueueReleaseBatch* right)
                {
                    return left->queue < right->queue;
                });

            const uint32 releaseCount = static_cast<uint32>(releases.size());
            for (RenderGraph::PlannedQueueBatchDiagnostic& batch :
                 plan.queueBatches)
            {
                batch.batchIndex += releaseCount;
                ++batch.dependencyLevel;
                for (uint32& prerequisite : batch.prerequisiteBatchIndices)
                {
                    prerequisite += releaseCount;
                }
            }
            for (RenderGraph::PlannedQueueSyncDiagnostic& sync :
                 plan.queueSyncs)
            {
                sync.sourceBatchIndex += releaseCount;
                sync.targetBatchIndex += releaseCount;
            }
            if (plan.terminalGraphicsBatchIndex != RVX_INVALID_INDEX)
            {
                plan.terminalGraphicsBatchIndex += releaseCount;
            }

            std::vector<RenderGraph::PlannedQueueBatchDiagnostic> batches;
            batches.reserve(plan.queueBatches.size() + releaseCount);
            for (uint32 releaseIndex = 0;
                 releaseIndex < releaseCount;
                 ++releaseIndex)
            {
                RenderGraph::PlannedQueueBatchDiagnostic batch;
                batch.batchIndex = releaseIndex;
                batch.dependencyLevel = 0;
                batch.queue = releases[releaseIndex]->queue;
                batch.syntheticInitialRelease = true;
                batches.push_back(std::move(batch));
            }
            for (RenderGraph::PlannedQueueBatchDiagnostic& batch :
                 plan.queueBatches)
            {
                batches.push_back(std::move(batch));
            }
            plan.queueBatches = std::move(batches);

            std::vector<uint32> batchIndexByPass(graph.passes.size(),
                                                 RVX_INVALID_INDEX);
            for (const RenderGraph::PlannedQueueBatchDiagnostic& batch :
                 plan.queueBatches)
            {
                for (uint32 passIndex : batch.passIndices)
                {
                    if (passIndex < batchIndexByPass.size())
                    {
                        batchIndexByPass[passIndex] = batch.batchIndex;
                    }
                }
            }

            const auto addPrerequisite =
                [&plan](uint32 sourceBatchIndex,
                        uint32 targetBatchIndex,
                        uint32 targetPassIndex)
            {
                if (sourceBatchIndex >= plan.queueBatches.size() ||
                    targetBatchIndex >= plan.queueBatches.size() ||
                    sourceBatchIndex == targetBatchIndex)
                {
                    return;
                }
                RenderGraph::PlannedQueueBatchDiagnostic& target =
                    plan.queueBatches[targetBatchIndex];
                if (std::find(target.prerequisiteBatchIndices.begin(),
                              target.prerequisiteBatchIndices.end(),
                              sourceBatchIndex) ==
                    target.prerequisiteBatchIndices.end())
                {
                    target.prerequisiteBatchIndices.push_back(
                        sourceBatchIndex);
                }
                const RenderGraph::PlannedQueueBatchDiagnostic& source =
                    plan.queueBatches[sourceBatchIndex];
                if (source.queue == target.queue)
                {
                    return;
                }

                const auto existing = std::find_if(
                    plan.queueSyncs.begin(),
                    plan.queueSyncs.end(),
                    [sourceBatchIndex, targetBatchIndex](
                        const RenderGraph::PlannedQueueSyncDiagnostic& sync)
                    {
                        return sync.sourceBatchIndex == sourceBatchIndex &&
                               sync.targetBatchIndex == targetBatchIndex;
                    });
                uint32 syncIndex = RVX_INVALID_INDEX;
                if (existing == plan.queueSyncs.end())
                {
                    RenderGraph::PlannedQueueSyncDiagnostic sync;
                    sync.syncIndex = static_cast<uint32>(
                        plan.queueSyncs.size());
                    sync.sourceBatchIndex = sourceBatchIndex;
                    sync.targetBatchIndex = targetBatchIndex;
                    sync.sourceQueue = source.queue;
                    sync.targetQueue = target.queue;
                    sync.reason = RenderGraph::DiagnosticSyncReason::
                        CrossQueueDependency;
                    sync.targetPassIndex = targetPassIndex;
                    syncIndex = sync.syncIndex;
                    plan.queueSyncs.push_back(std::move(sync));
                }
                else
                {
                    syncIndex = existing->syncIndex;
                }
                if (std::find(target.prerequisiteSyncIndices.begin(),
                              target.prerequisiteSyncIndices.end(),
                              syncIndex) ==
                    target.prerequisiteSyncIndices.end())
                {
                    target.prerequisiteSyncIndices.push_back(syncIndex);
                }
            };

            for (uint32 releaseIndex = 0;
                 releaseIndex < releaseCount;
                 ++releaseIndex)
            {
                const InitialQueueReleaseBatch& release =
                    *releases[releaseIndex];
                for (uint32 targetPassIndex : release.targetPassIndices)
                {
                    if (targetPassIndex < batchIndexByPass.size() &&
                        batchIndexByPass[targetPassIndex] != RVX_INVALID_INDEX)
                    {
                        addPrerequisite(releaseIndex,
                                        batchIndexByPass[targetPassIndex],
                                        targetPassIndex);
                    }
                }
                if (release.targetsTerminal &&
                    plan.terminalGraphicsBatchIndex != RVX_INVALID_INDEX)
                {
                    addPrerequisite(releaseIndex,
                                    plan.terminalGraphicsBatchIndex,
                                    RVX_INVALID_INDEX);
                }

                const auto sameQueueBatch = std::find_if(
                    plan.queueBatches.begin() + releaseCount,
                    plan.queueBatches.end(),
                    [&release](
                        const RenderGraph::PlannedQueueBatchDiagnostic& batch)
                    {
                        return batch.queue == release.queue;
                    });
                if (sameQueueBatch != plan.queueBatches.end())
                {
                    addPrerequisite(releaseIndex,
                                    sameQueueBatch->batchIndex,
                                    sameQueueBatch->passIndices.empty()
                                        ? RVX_INVALID_INDEX
                                        : sameQueueBatch->passIndices.front());
                }
            }

            for (RenderGraph::PlannedQueueBatchDiagnostic& batch :
                 plan.queueBatches)
            {
                std::sort(batch.prerequisiteBatchIndices.begin(),
                          batch.prerequisiteBatchIndices.end());
                std::sort(batch.prerequisiteSyncIndices.begin(),
                          batch.prerequisiteSyncIndices.end());
            }

            plan.queueBatchCount = static_cast<uint32>(
                plan.queueBatches.size());
            plan.queueSyncCount = static_cast<uint32>(plan.queueSyncs.size());
            plan.crossQueueSyncCount = static_cast<uint32>(std::count_if(
                plan.queueSyncs.begin(),
                plan.queueSyncs.end(),
                [](const RenderGraph::PlannedQueueSyncDiagnostic& sync)
                {
                    return sync.reason == RenderGraph::DiagnosticSyncReason::
                        CrossQueueDependency;
                }));
            plan.computeBatchCount += static_cast<uint32>(std::count_if(
                releases.begin(),
                releases.end(),
                [](const InitialQueueReleaseBatch* release)
                {
                    return release->queue ==
                        RenderGraph::DiagnosticExecutionQueue::Compute;
                }));
            plan.copyBatchCount += static_cast<uint32>(std::count_if(
                releases.begin(),
                releases.end(),
                [](const InitialQueueReleaseBatch* release)
                {
                    return release->queue ==
                        RenderGraph::DiagnosticExecutionQueue::Copy;
                }));
            ++plan.dependencyLevelCount;
            if (releaseCount > 1)
            {
                ++plan.asyncOverlapCandidateLevelCount;
            }
            return plan;
        }
    } // namespace

    RGAccessDesc MakeRGAccessDesc(
        RHIResourceState state,
        RHIShaderStage shaderStages,
        RHIDiscardIntent discardIntent)
    {
        return ToLogicalAccess(
            MakeRHIAccessSnapshot(state, shaderStages),
            shaderStages,
            discardIntent);
    }

    class RenderGraph::Impl : public RenderGraphImpl
    {
    public:
        uint64 graphIdentity = AllocateRenderGraphIdentity();
        uint64 recordingGeneration = 1;
    };

    std::vector<RenderGraph::PassDiagnostic> BuildRenderGraphPassDiagnostics(const RenderGraphImpl& graph)
    {
        return BuildPassDiagnostics(graph);
    }

    RenderGraph::SubmissionPlan BuildRenderGraphSubmissionPlan(const RenderGraphImpl& graph)
    {
        return AddInitialQueueReleaseBatches(graph, BuildSubmissionPlan(graph));
    }

    RGTextureHandle RGTextureHandle::Subresource(uint32 mipLevel, uint32 arraySlice) const
    {
        RGTextureHandle handle = *this;
        handle.hasSubresourceRange = true;
        handle.subresourceRange = RHISubresourceRange{mipLevel, 1, arraySlice, 1, RHITextureAspect::Color};
        return handle;
    }

    RGTextureHandle RGTextureHandle::MipRange(uint32 baseMip, uint32 mipCount) const
    {
        RGTextureHandle handle = *this;
        handle.hasSubresourceRange = true;
        handle.subresourceRange = RHISubresourceRange{baseMip, mipCount, 0, RVX_ALL_LAYERS, RHITextureAspect::Color};
        return handle;
    }

    RGBufferHandle RGBufferHandle::Range(uint64 offset, uint64 size) const
    {
        RGBufferHandle handle = *this;
        handle.hasRange = true;
        handle.rangeOffset = offset;
        handle.rangeSize = size;
        return handle;
    }

    class RenderGraphBuilder::Impl
    {
    public:
        RenderGraph* graph = nullptr;
        std::vector<TextureResource>* textures = nullptr;
        std::vector<BufferResource>* buffers = nullptr;
        std::vector<TextureViewResource>* textureViews = nullptr;
        std::vector<Ref<RefCounted>>* executionResources = nullptr;
        Pass* pass = nullptr;
        const RHICapabilities* capabilities = nullptr;
        RenderGraph::QueueExecutionMode queueExecutionMode =
            RenderGraph::QueueExecutionMode::GraphicsOnly;
        uint32* compatibilityStateProjectionCount = nullptr;
        uint64 graphIdentity = 0;
        uint64 recordingGeneration = 0;

        bool Owns(RGTextureHandle texture) const
        {
            return HasCurrentHandleProvenance(texture.graphIdentity,
                                              texture.recordingGeneration,
                                              graphIdentity,
                                              recordingGeneration);
        }

        bool Owns(RGBufferHandle buffer) const
        {
            return HasCurrentHandleProvenance(buffer.graphIdentity,
                                              buffer.recordingGeneration,
                                              graphIdentity,
                                              recordingGeneration);
        }

        bool Owns(RGTextureViewHandle view) const
        {
            return HasCurrentHandleProvenance(view.graphIdentity,
                                              view.recordingGeneration,
                                              graphIdentity,
                                              recordingGeneration);
        }

        void RecordInvalidUsage(ResourceType type, RGAccessType access) const
        {
            if (pass == nullptr)
            {
                return;
            }

            ResourceUsage usage;
            usage.type = type;
            usage.index = RVX_INVALID_INDEX;
            usage.access = access;
            pass->usages.push_back(usage);
        }
    };

    RenderGraphPassContext::RenderGraphPassContext(
        RenderGraph& graph,
        RHICommandContext& commands,
        bool* semanticExecutionSucceeded,
        std::string* semanticExecutionDiagnostic)
        : m_graph(&graph)
        , m_commands(&commands)
        , m_semanticExecutionSucceeded(semanticExecutionSucceeded)
        , m_semanticExecutionDiagnostic(semanticExecutionDiagnostic)
    {
    }

    RHICommandContext& RenderGraphPassContext::Commands() const
    {
        RVX_ASSERT_MSG(m_commands != nullptr,
                       "RenderGraph pass context has no command recorder");
        return *m_commands;
    }

    RHITexture* RenderGraphPassContext::GetTexture(
        RGTextureHandle handle) const
    {
        return m_graph ? m_graph->ResolveTexture(handle) : nullptr;
    }

    RHIBuffer* RenderGraphPassContext::GetBuffer(RGBufferHandle handle) const
    {
        return m_graph ? m_graph->ResolveBuffer(handle) : nullptr;
    }

    RHITextureView* RenderGraphPassContext::GetTextureView(
        RGTextureViewHandle handle) const
    {
        return m_graph ? m_graph->ResolveTextureView(handle) : nullptr;
    }

    bool RenderGraphPassContext::RetainSubmissionResource(
        Ref<RefCounted> resource) const
    {
        return m_graph &&
               m_graph->RetainExecutionResource(std::move(resource));
    }

    RGConstantRange RenderGraphPassContext::UploadConstants(
        IRHIDevice& device, const void* data, uint64 byteCount, const char* debugName) const
    {
        constexpr uint64 PageSize = 64u * 1024u;
        if (!m_graph || !data || byteCount == 0 || byteCount > PageSize)
        {
            return {};
        }
        RenderGraphImpl& graph = *m_graph->m_impl;
        const auto& limits = device.GetCapabilities();
        const uint64 requiredAlignment = limits.constantBufferRangeAlignment;
        if (graph.device != &device || graph.runtimeState != RenderGraphRuntimeState::ResourcesRealized ||
            requiredAlignment > PageSize || (requiredAlignment & (requiredAlignment - 1u)) != 0u)
        {
            return {};
        }
        const uint64 alignment = std::max<uint64>(256, requiredAlignment);
        const uint64 size = (byteCount + alignment - 1u) & ~(alignment - 1u);
        if (size > limits.maxConstantBufferRange)
        {
            return {};
        }
        const bool pack = requiredAlignment != 0;
        std::lock_guard lock(graph.executionResourceMutex);
        RHIBuffer* buffer = nullptr;
        if (pack && graph.constantPageIndex < graph.executionResources.size() &&
            graph.constantCursor <= PageSize - size)
        {
            buffer = static_cast<RHIBuffer*>(graph.executionResources[graph.constantPageIndex].Get());
        }
        if (!buffer)
        {
            RHIBufferDesc desc;
            desc.size = pack ? PageSize : size;
            desc.usage = RHIBufferUsage::Constant;
            desc.memoryType = RHIMemoryType::Upload;
            desc.debugName = pack ? "Graph.RecordConstants" : debugName;
            RHIBufferRef page = device.CreateBuffer(desc);
            if (!page || page->GetSize() < desc.size)
            {
                return {};
            }
            buffer = page.Get();
            graph.executionResources.emplace_back(std::move(page));
            graph.constantPageIndex = graph.executionResources.size() - 1;
            graph.constantCursor = 0;
        }

        const uint64 offset = graph.constantCursor;
        auto range = buffer->MapWriteRange(offset, size);
        if (!range.IsValid())
        {
            graph.ForgetConstantPage();
            return {};
        }
        std::memcpy(range.GetData(), data, static_cast<size_t>(byteCount));
        std::memset(static_cast<uint8*>(range.GetData()) + byteCount, 0,
                    static_cast<size_t>(size - byteCount));
        if (!buffer->CommitMappedWriteRange(std::move(range)).IsPublished())
        {
            // Retain all earlier slices even when this page cannot be used
            // further. The caller reports a semantic recording failure.
            graph.ForgetConstantPage();
            return {};
        }
        graph.constantCursor += size;
        return {buffer, offset, size};
    }

    RenderGraph::RenderGraph() : m_impl(std::make_unique<Impl>())
    {
        m_impl->owner = this;
    }
    RenderGraph::~RenderGraph() = default;

    void RenderGraph::ConfigureDeviceForValidation(IRHIDevice* device)
    {
        m_impl->device = device;
        m_impl->hasCapabilitySnapshot = device != nullptr;
        m_impl->capabilitySnapshot = device
            ? device->GetCapabilities()
            : RHICapabilities{};
        m_impl->enableMemoryAliasing =
            m_impl->memoryAliasingRequested && device &&
            m_impl->capabilitySnapshot.supportsExplicitAliasingBarriers;
    }

    void RenderGraph::ConfigurePoolForValidation(
        TransientResourcePool* pool)
    {
        m_impl->transientResourcePool = pool;
    }

    bool RenderGraph::SetQueueExecutionModeForValidation(
        QueueExecutionMode mode)
    {
        if (!CanMutateDefinition(*m_impl, "queue policy change") ||
            !m_impl->passes.empty())
        {
            RVX_CORE_ERROR(
                "RenderGraph queue execution mode cannot change after passes are recorded");
            return false;
        }
        m_impl->queueExecutionMode = mode;
        return true;
    }

    RenderGraph::QueueExecutionMode RenderGraph::GetQueueExecutionMode() const
    {
        return m_impl->queueExecutionMode;
    }

    void RenderGraph::SetParallelRecordingEnabledForValidation(
        bool enabled) noexcept
    {
        if (!CanMutateDefinition(*m_impl, "parallel recording policy change"))
            return;
        m_impl->parallelRecordingEnabled = enabled;
    }

    bool RenderGraph::IsParallelRecordingEnabled() const noexcept
    {
        return m_impl->parallelRecordingEnabled;
    }

    uint64 RenderGraph::GetGraphIdentity() const
    {
        return m_impl->graphIdentity;
    }

    uint64 RenderGraph::GetRecordingGeneration() const
    {
        return m_impl->recordingGeneration;
    }

    size_t RenderGraph::GetRecordedPassCount() const noexcept
    {
        return m_impl->passes.size();
    }

    std::string RenderGraph::GetRecordedPassName(size_t index) const
    {
        return index < m_impl->passes.size() ? m_impl->passes[index].name : std::string{};
    }

    std::vector<RenderGraph::PassOutcome> RenderGraph::GetPassOutcomes() const
    {
        std::vector<PassOutcome> outcomes;
        outcomes.reserve(m_impl->passes.size());
        for (const Pass& pass : m_impl->passes)
        {
            outcomes.push_back({pass.name, pass.culled, pass.executedLastRun,
                                pass.semanticExecutionSucceededLastRun,
                                pass.semanticExecutionDiagnostic});
        }
        return outcomes;
    }

    bool RenderGraph::DidPassSucceed(size_t index, std::string_view name) const noexcept
    {
        if (index >= m_impl->passes.size())
            return false;
        const Pass& pass = m_impl->passes[index];
        return pass.name == name && !pass.culled && pass.executedLastRun &&
               pass.semanticExecutionSucceededLastRun;
    }

    bool RenderGraph::ObserveExecution(
        std::shared_ptr<IRenderGraphExecutionTerminalObserver> observer)
    {
        if (!observer || !CanMutateDefinition(*m_impl, "execution observer"))
            return false;
        m_impl->executionObservers.push_back(std::move(observer));
        return true;
    }

    RGTextureHandle RenderGraph::CreateTexture(const RHITextureDesc& desc, RenderWorkClass workClass)
    {
        if (!CanMutateDefinition(*m_impl, "texture creation"))
            return {};

        TextureResource resource;
        resource.desc = desc;
        resource.workClass = workClass;
        resource.initialState = RHIResourceState::Undefined;
        resource.currentState = resource.initialState;
        resource.initialAccessSnapshot = MakeRHITextureAccessSnapshot(
            RHIResourceState::Undefined,
            RHIShaderStage::None,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Invalid);
        resource.currentAccessSnapshot = resource.initialAccessSnapshot;
        resource.imported = false;
        m_impl->AppendTextureResource(std::move(resource));
        return RGTextureHandle{
            static_cast<uint32>(m_impl->textures.size() - 1),
            false,
            RHISubresourceRange::All(),
            m_impl->graphIdentity,
            m_impl->recordingGeneration};
    }

    RGBufferHandle RenderGraph::CreateBuffer(const RHIBufferDesc& desc, RenderWorkClass workClass)
    {
        if (!CanMutateDefinition(*m_impl, "buffer creation"))
            return {};

        BufferResource resource;
        resource.desc = desc;
        resource.workClass = workClass;
        resource.initialState = RHIResourceState::Undefined;
        resource.currentState = resource.initialState;
        resource.initialAccessSnapshot = MakeRHIBufferAccessSnapshot(
            RHIResourceState::Undefined,
            RHIShaderStage::None,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Invalid);
        resource.currentAccessSnapshot = resource.initialAccessSnapshot;
        resource.imported = false;
        m_impl->AppendBufferResource(std::move(resource));
        return RGBufferHandle{
            static_cast<uint32>(m_impl->buffers.size() - 1),
            false,
            0,
            RVX_WHOLE_SIZE,
            m_impl->graphIdentity,
            m_impl->recordingGeneration};
    }

    RGTextureViewHandle RenderGraph::CreateTextureView(
        RGTextureHandle texture,
        const RHITextureViewDesc& desc)
    {
        if (!CanMutateDefinition(*m_impl, "texture view creation"))
            return {};

        if (!texture.IsValid() ||
            !HasCurrentHandleProvenance(texture.graphIdentity,
                                        texture.recordingGeneration,
                                        m_impl->graphIdentity,
                                        m_impl->recordingGeneration) ||
            texture.index >= m_impl->textures.size())
        {
            return {};
        }

        TextureViewResource resource;
        resource.texture = texture;
        resource.desc = desc;
        if (desc.debugName)
            resource.debugName = desc.debugName;
        resource.desc.debugName = nullptr;
        m_impl->textureViews.push_back(std::move(resource));
        return RGTextureViewHandle{
            static_cast<uint32>(m_impl->textureViews.size() - 1u),
            m_impl->graphIdentity,
            m_impl->recordingGeneration};
    }

    RGTextureHandle RenderGraph::ImportTexture(
        RHITextureRef texture,
        RHIResourceState initialState,
        const RGImportedResourceMetadata& metadata)
    {
        if (!CanMutateDefinition(*m_impl, "texture import") ||
            !IsValidImportedResourceMetadata(metadata, "texture"))
            return {};
        ++m_impl->compatibilityStateProjectionCount;
        return ImportTexture(
            std::move(texture),
            MakeRHITextureAccessSnapshot(initialState),
            metadata);
    }

    RGTextureHandle RenderGraph::ImportTexture(
        RHITextureRef texture,
        const RHITextureAccessSnapshot& initialAccess,
        const RGImportedResourceMetadata& metadata)
    {
        if (!CanMutateDefinition(*m_impl, "texture import") ||
            !IsValidImportedResourceMetadata(metadata, "texture"))
            return {};

        TextureResource resource;
        RHITexture* textureRaw = texture.Get();
        resource.strongBinding = std::move(texture);
        resource.binding = RGPhysicalBinding::Imported;
        if (textureRaw)
        {
            resource.desc.width = textureRaw->GetWidth();
            resource.desc.height = textureRaw->GetHeight();
            resource.desc.depth = textureRaw->GetDepth();
            resource.desc.mipLevels = textureRaw->GetMipLevels();
            resource.desc.arraySize = textureRaw->GetArraySize();
            resource.desc.format = textureRaw->GetFormat();
            resource.desc.usage = textureRaw->GetUsage();
            resource.desc.dimension = textureRaw->GetDimension();
            resource.desc.sampleCount = textureRaw->GetSampleCount();
        }
        resource.initialAccessSnapshot = initialAccess;
        resource.currentAccessSnapshot = initialAccess;
        resource.initialState = ProjectRHIResourceState(initialAccess.uniformAccess);
        resource.currentState = resource.initialState;
        resource.imported = true;
        resource.importedDiagnosticName = metadata.diagnosticName;
        resource.importedResourceClass = metadata.resourceClass;
        m_impl->AppendTextureResource(std::move(resource));
        return RGTextureHandle{
            static_cast<uint32>(m_impl->textures.size() - 1),
            false,
            RHISubresourceRange::All(),
            m_impl->graphIdentity,
            m_impl->recordingGeneration};
    }

    RGBufferHandle RenderGraph::ImportBuffer(
        RHIBufferRef buffer,
        RHIResourceState initialState,
        const RGImportedResourceMetadata& metadata)
    {
        if (!CanMutateDefinition(*m_impl, "buffer import") ||
            !IsValidImportedResourceMetadata(metadata, "buffer"))
            return {};
        ++m_impl->compatibilityStateProjectionCount;
        return ImportBuffer(
            std::move(buffer),
            MakeRHIBufferAccessSnapshot(initialState),
            metadata);
    }

    RGBufferHandle RenderGraph::ImportBuffer(
        RHIBufferRef buffer,
        const RHIBufferAccessSnapshot& initialAccess,
        const RGImportedResourceMetadata& metadata)
    {
        if (!CanMutateDefinition(*m_impl, "buffer import") ||
            !IsValidImportedResourceMetadata(metadata, "buffer"))
            return {};

        BufferResource resource;
        RHIBuffer* bufferRaw = buffer.Get();
        resource.strongBinding = std::move(buffer);
        resource.binding = RGPhysicalBinding::Imported;
        if (bufferRaw)
        {
            resource.desc.size = bufferRaw->GetSize();
            resource.desc.usage = bufferRaw->GetUsage();
            resource.desc.memoryType = bufferRaw->GetMemoryType();
            resource.desc.stride = bufferRaw->GetStride();
        }
        resource.initialAccessSnapshot = initialAccess;
        resource.currentAccessSnapshot = initialAccess;
        resource.initialState = ProjectRHIResourceState(initialAccess.uniformAccess);
        resource.currentState = resource.initialState;
        resource.imported = true;
        resource.importedDiagnosticName = metadata.diagnosticName;
        resource.importedResourceClass = metadata.resourceClass;
        m_impl->AppendBufferResource(std::move(resource));
        return RGBufferHandle{
            static_cast<uint32>(m_impl->buffers.size() - 1),
            false,
            0,
            RVX_WHOLE_SIZE,
            m_impl->graphIdentity,
            m_impl->recordingGeneration};
    }

    RGTextureHandle RenderGraph::ImportTextureBorrowedForValidation(
        RHITexture* texture,
        const RHITextureAccessSnapshot& initialAccess,
        const RGImportedResourceMetadata& metadata)
    {
        if (!CanMutateDefinition(*m_impl, "borrowed texture import") ||
            !IsValidImportedResourceMetadata(metadata, "texture"))
            return {};

        TextureResource resource;
        resource.borrowedValidationBinding = texture;
        resource.binding = RGPhysicalBinding::BorrowedValidation;
        if (texture)
        {
            resource.desc.width = texture->GetWidth();
            resource.desc.height = texture->GetHeight();
            resource.desc.depth = texture->GetDepth();
            resource.desc.mipLevels = texture->GetMipLevels();
            resource.desc.arraySize = texture->GetArraySize();
            resource.desc.format = texture->GetFormat();
            resource.desc.usage = texture->GetUsage();
            resource.desc.dimension = texture->GetDimension();
            resource.desc.sampleCount = texture->GetSampleCount();
        }
        resource.initialAccessSnapshot = initialAccess;
        resource.currentAccessSnapshot = initialAccess;
        resource.initialState =
            ProjectRHIResourceState(initialAccess.uniformAccess);
        resource.currentState = resource.initialState;
        resource.imported = true;
        resource.importedDiagnosticName = metadata.diagnosticName;
        resource.importedResourceClass = metadata.resourceClass;
        m_impl->AppendTextureResource(std::move(resource));
        return RGTextureHandle{
            static_cast<uint32>(m_impl->textures.size() - 1),
            false,
            RHISubresourceRange::All(),
            m_impl->graphIdentity,
            m_impl->recordingGeneration};
    }

    RGBufferHandle RenderGraph::ImportBufferBorrowedForValidation(
        RHIBuffer* buffer,
        const RHIBufferAccessSnapshot& initialAccess,
        const RGImportedResourceMetadata& metadata)
    {
        if (!CanMutateDefinition(*m_impl, "borrowed buffer import") ||
            !IsValidImportedResourceMetadata(metadata, "buffer"))
            return {};

        BufferResource resource;
        resource.borrowedValidationBinding = buffer;
        resource.binding = RGPhysicalBinding::BorrowedValidation;
        if (buffer)
        {
            resource.desc.size = buffer->GetSize();
            resource.desc.usage = buffer->GetUsage();
            resource.desc.memoryType = buffer->GetMemoryType();
            resource.desc.stride = buffer->GetStride();
        }
        resource.initialAccessSnapshot = initialAccess;
        resource.currentAccessSnapshot = initialAccess;
        resource.initialState =
            ProjectRHIResourceState(initialAccess.uniformAccess);
        resource.currentState = resource.initialState;
        resource.imported = true;
        resource.importedDiagnosticName = metadata.diagnosticName;
        resource.importedResourceClass = metadata.resourceClass;
        m_impl->AppendBufferResource(std::move(resource));
        return RGBufferHandle{
            static_cast<uint32>(m_impl->buffers.size() - 1),
            false,
            0,
            RVX_WHOLE_SIZE,
            m_impl->graphIdentity,
            m_impl->recordingGeneration};
    }

    void RenderGraph::SetExportState(RGTextureHandle texture, RHIResourceState finalState)
    {
        if (!CanMutateDefinition(*m_impl, "texture export declaration"))
            return;
        ++m_impl->compatibilityStateProjectionCount;
        SetExportAccess(texture, MakeRHIAccessSnapshot(finalState));
    }

    void RenderGraph::SetExportState(RGBufferHandle buffer, RHIResourceState finalState)
    {
        if (!CanMutateDefinition(*m_impl, "buffer export declaration"))
            return;
        ++m_impl->compatibilityStateProjectionCount;
        SetExportAccess(buffer, MakeRHIAccessSnapshot(finalState));
    }

    void RenderGraph::SetExportAccess(
        RGTextureHandle texture,
        const RHIAccessSnapshot& finalAccess)
    {
        if (!CanMutateDefinition(*m_impl, "texture export declaration"))
            return;
        if (!texture.IsValid() ||
            !HasCurrentHandleProvenance(texture.graphIdentity,
                                        texture.recordingGeneration,
                                        m_impl->graphIdentity,
                                        m_impl->recordingGeneration) ||
            texture.index >= m_impl->textures.size())
            return;
        auto& resource = m_impl->textures[texture.index];
        resource.exportAccess = finalAccess;
        resource.exportState = ProjectRHIResourceState(finalAccess);
    }

    void RenderGraph::SetExportAccess(
        RGBufferHandle buffer,
        const RHIAccessSnapshot& finalAccess)
    {
        if (!CanMutateDefinition(*m_impl, "buffer export declaration"))
            return;
        if (!buffer.IsValid() ||
            !HasCurrentHandleProvenance(buffer.graphIdentity,
                                        buffer.recordingGeneration,
                                        m_impl->graphIdentity,
                                        m_impl->recordingGeneration) ||
            buffer.index >= m_impl->buffers.size())
            return;
        auto& resource = m_impl->buffers[buffer.index];
        resource.exportAccess = finalAccess;
        resource.exportState = ProjectRHIResourceState(finalAccess);
    }

    RHITextureAccessSnapshot RenderGraph::GetRealizedAccess(RGTextureHandle texture) const
    {
        if (!texture.IsValid() ||
            !HasCurrentHandleProvenance(texture.graphIdentity,
                                        texture.recordingGeneration,
                                        m_impl->graphIdentity,
                                        m_impl->recordingGeneration) ||
            texture.index >= m_impl->textures.size())
            return {};

        const auto& resource = m_impl->textures[texture.index];
        if (m_impl->runtimeState != RenderGraphRuntimeState::Recorded &&
            m_impl->runtimeState != RenderGraphRuntimeState::Transferred)
            return resource.initialAccessSnapshot;
        if (!resource.subresourceAccesses)
            return resource.currentAccessSnapshot;
        RHITextureAccessSnapshot result = resource.currentAccessSnapshot;
        result.subresourceOverrides.clear();
        for (const auto& [key, access] : *resource.subresourceAccesses)
        {
            const uint32 mipLevels = std::max(1u, resource.desc.mipLevels);
            result.subresourceOverrides.push_back({
                RHISubresourceRange{key % mipLevels,
                                    1,
                                    key / mipLevels,
                                    1,
                                    IsDepthFormat(resource.desc.format)
                                        ? RHITextureAspect::Depth
                                        : RHITextureAspect::Color},
                access});
        }
        std::sort(
            result.subresourceOverrides.begin(),
            result.subresourceOverrides.end(),
            [](const RHITextureSubresourceAccessSnapshot& lhs,
               const RHITextureSubresourceAccessSnapshot& rhs)
            {
                if (lhs.range.baseArrayLayer != rhs.range.baseArrayLayer)
                    return lhs.range.baseArrayLayer < rhs.range.baseArrayLayer;
                if (lhs.range.baseMipLevel != rhs.range.baseMipLevel)
                    return lhs.range.baseMipLevel < rhs.range.baseMipLevel;
                return lhs.range.aspect < rhs.range.aspect;
            });
        return result;
    }

    RHIBufferAccessSnapshot RenderGraph::GetRealizedAccess(RGBufferHandle buffer) const
    {
        if (!buffer.IsValid() ||
            !HasCurrentHandleProvenance(buffer.graphIdentity,
                                        buffer.recordingGeneration,
                                        m_impl->graphIdentity,
                                        m_impl->recordingGeneration) ||
            buffer.index >= m_impl->buffers.size())
            return {};

        const auto& resource = m_impl->buffers[buffer.index];
        if (m_impl->runtimeState != RenderGraphRuntimeState::Recorded &&
            m_impl->runtimeState != RenderGraphRuntimeState::Transferred)
            return resource.initialAccessSnapshot;
        RHIBufferAccessSnapshot result = resource.currentAccessSnapshot;
        result.rangeOverrides.clear();
        for (const auto& range : resource.rangeStates)
        {
            result.rangeOverrides.push_back({range.offset, range.size, range.access});
        }
        return result;
    }

    RHITexture* RenderGraph::ResolveTexture(RGTextureHandle handle) const
    {
        if (!handle.IsValid() ||
            !HasCurrentHandleProvenance(handle.graphIdentity,
                                        handle.recordingGeneration,
                                        m_impl->graphIdentity,
                                        m_impl->recordingGeneration) ||
            handle.index >= m_impl->textures.size())
            return nullptr;
        return m_impl->textures[handle.index].GetTexture();
    }

    RHIBuffer* RenderGraph::ResolveBuffer(RGBufferHandle handle) const
    {
        if (!handle.IsValid() ||
            !HasCurrentHandleProvenance(handle.graphIdentity,
                                        handle.recordingGeneration,
                                        m_impl->graphIdentity,
                                        m_impl->recordingGeneration) ||
            handle.index >= m_impl->buffers.size())
            return nullptr;
        return m_impl->buffers[handle.index].GetBuffer();
    }

    RHIResourceInstanceId RenderGraph::GetImportedTextureInstanceId(
        RGTextureHandle handle) const noexcept
    {
        const auto& range = handle.subresourceRange;
        if (!handle.IsValid() || handle.hasSubresourceRange ||
            range.baseMipLevel || range.baseArrayLayer ||
            range.mipLevelCount != RVX_ALL_MIPS || range.arrayLayerCount != RVX_ALL_LAYERS ||
            range.aspect != RHISubresourceRange::All().aspect ||
            !HasCurrentHandleProvenance(handle.graphIdentity, handle.recordingGeneration,
                                        m_impl->graphIdentity, m_impl->recordingGeneration) ||
            handle.index >= m_impl->textures.size())
            return {};
        const auto& texture = m_impl->textures[handle.index];
        if (!texture.imported || texture.binding != RGPhysicalBinding::Imported ||
            !texture.strongBinding)
            return {};
        return texture.strongBinding->GetResourceInstanceId();
    }

    const RHITextureDesc* RenderGraph::GetTextureDesc(RGTextureHandle handle) const
    {
        if (!handle.IsValid() ||
            !HasCurrentHandleProvenance(handle.graphIdentity,
                                        handle.recordingGeneration,
                                        m_impl->graphIdentity,
                                        m_impl->recordingGeneration) ||
            handle.index >= m_impl->textures.size())
            return nullptr;
        RVX_ASSERT(m_impl->textureDescSnapshots.size() == m_impl->textures.size());
        return &m_impl->textureDescSnapshots[handle.index];
    }

    const RHIBufferDesc* RenderGraph::GetBufferDesc(RGBufferHandle handle) const
    {
        if (!handle.IsValid() ||
            !HasCurrentHandleProvenance(handle.graphIdentity,
                                        handle.recordingGeneration,
                                        m_impl->graphIdentity,
                                        m_impl->recordingGeneration) ||
            handle.index >= m_impl->buffers.size())
            return nullptr;
        RVX_ASSERT(m_impl->bufferDescSnapshots.size() == m_impl->buffers.size());
        return &m_impl->bufferDescSnapshots[handle.index];
    }

    RHITextureView* RenderGraph::ResolveTextureView(
        RGTextureViewHandle handle) const
    {
        if (!handle.IsValid() ||
            !HasCurrentHandleProvenance(handle.graphIdentity,
                                        handle.recordingGeneration,
                                        m_impl->graphIdentity,
                                        m_impl->recordingGeneration) ||
            handle.index >= m_impl->textureViews.size())
        {
            return nullptr;
        }
        return m_impl->textureViews[handle.index].realizedView.Get();
    }

    bool RenderGraph::RetainImportedResourceOwner(Ref<RefCounted> owner)
    {
        if (!owner || !CanMutateDefinition(*m_impl, "resource owner import"))
            return false;
        try
        {
            m_impl->importedResourceOwners.push_back(std::move(owner));
            return true;
        }
        catch (const std::bad_alloc&)
        {
            return false;
        }
    }

    bool RenderGraph::RetainExecutionResource(Ref<RefCounted> resource)
    {
        if (!resource ||
            m_impl->runtimeState == RenderGraphRuntimeState::Transferred)
            return false;
        std::lock_guard lock(m_impl->executionResourceMutex);
        m_impl->executionResources.push_back(std::move(resource));
        return true;
    }

    void RenderGraph::AddPassInternal(
        const char* name,
        RenderGraphPassType type,
        RenderGraphQueueAffinity queueAffinity,
        std::function<void(RenderGraphBuilder&)> setup,
        std::function<void(RenderGraphPassContext&)> execute)
    {
        if (!CanMutateDefinition(*m_impl, "pass creation"))
            return;

        Pass pass;
        pass.name = name ? name : "RenderPass";
        pass.type = type;
        pass.queueAffinity = queueAffinity;
        pass.plannedExecutionQueue = GetPlannedExecutionQueue(
            GetPhysicalDomain(
                m_impl->hasCapabilitySnapshot
                    ? &m_impl->capabilitySnapshot
                    : nullptr,
                type,
                queueAffinity,
                m_impl->queueExecutionMode));
        pass.execute = std::move(execute);

        RenderGraphBuilder builder;
        RenderGraphBuilder::Impl builderImpl;
        builderImpl.graph = this;
        builderImpl.textures = &m_impl->textures;
        builderImpl.buffers = &m_impl->buffers;
        builderImpl.textureViews = &m_impl->textureViews;
        builderImpl.executionResources = &m_impl->executionResources;
        builderImpl.pass = &pass;
        builderImpl.capabilities = m_impl->hasCapabilitySnapshot
            ? &m_impl->capabilitySnapshot
            : nullptr;
        builderImpl.queueExecutionMode = m_impl->queueExecutionMode;
        builderImpl.compatibilityStateProjectionCount = &m_impl->compatibilityStateProjectionCount;
        builderImpl.graphIdentity = m_impl->graphIdentity;
        builderImpl.recordingGeneration = m_impl->recordingGeneration;
        builder.m_impl = &builderImpl;
        if (setup)
        {
            const ScopedRenderSetupMeasurement measure(pass.name, RenderSetupScope::Pass);
            setup(builder);
        }

        const GPUQueueDomain physicalDomain = GetPhysicalDomain(
            m_impl->hasCapabilitySnapshot
                ? &m_impl->capabilitySnapshot
                : nullptr,
            type,
            queueAffinity,
            m_impl->queueExecutionMode);
        for (ResourceUsage& usage : pass.usages)
        {
            usage.desiredAccess.domain = physicalDomain;
        }

        m_impl->passes.push_back(std::move(pass));
    }

    void RenderGraphPassContext::MarkExecutionFailed(
        const char* diagnostic) const noexcept
    {
        if (m_semanticExecutionSucceeded != nullptr)
        {
            *m_semanticExecutionSucceeded = false;
        }
        if (m_semanticExecutionDiagnostic == nullptr)
        {
            return;
        }
        try
        {
            *m_semanticExecutionDiagnostic = diagnostic != nullptr
                ? diagnostic
                : "RenderGraph pass did not record its required work";
        }
        catch (...)
        {
            m_semanticExecutionDiagnostic->clear();
        }
    }

    RGTextureHandle RenderGraphBuilder::CreateTexture(
        const RHITextureDesc& desc, RenderWorkClass workClass)
    {
        return m_impl && m_impl->graph
            ? m_impl->graph->CreateTexture(desc, workClass)
            : RGTextureHandle{};
    }

    RGBufferHandle RenderGraphBuilder::CreateBuffer(
        const RHIBufferDesc& desc, RenderWorkClass workClass)
    {
        return m_impl && m_impl->graph
            ? m_impl->graph->CreateBuffer(desc, workClass)
            : RGBufferHandle{};
    }

    RGTextureHandle RenderGraphBuilder::ImportTexture(
        RHITextureRef texture,
        RHIResourceState initialState,
        const RGImportedResourceMetadata& metadata)
    {
        if (!m_impl || !m_impl->graph || !texture)
            return {};
        const RGTextureHandle handle =
            m_impl->graph->ImportTexture(std::move(texture), initialState, metadata);
        return handle;
    }

    RGTextureHandle RenderGraphBuilder::ImportTexture(
        RHITextureRef texture,
        const RHITextureAccessSnapshot& initialAccess,
        const RGImportedResourceMetadata& metadata)
    {
        if (!m_impl || !m_impl->graph || !texture)
            return {};
        const RGTextureHandle handle =
            m_impl->graph->ImportTexture(std::move(texture), initialAccess, metadata);
        return handle;
    }

    RGBufferHandle RenderGraphBuilder::ImportBuffer(
        RHIBufferRef buffer,
        RHIResourceState initialState,
        const RGImportedResourceMetadata& metadata)
    {
        if (!m_impl || !m_impl->graph || !buffer)
            return {};
        const RGBufferHandle handle =
            m_impl->graph->ImportBuffer(std::move(buffer), initialState, metadata);
        return handle;
    }

    RGBufferHandle RenderGraphBuilder::ImportBuffer(
        RHIBufferRef buffer,
        const RHIBufferAccessSnapshot& initialAccess,
        const RGImportedResourceMetadata& metadata)
    {
        if (!m_impl || !m_impl->graph || !buffer)
            return {};
        const RGBufferHandle handle =
            m_impl->graph->ImportBuffer(std::move(buffer), initialAccess, metadata);
        return handle;
    }

    const RHITextureDesc* RenderGraphBuilder::GetTextureDesc(
        RGTextureHandle texture) const
    {
        return m_impl && m_impl->graph
            ? m_impl->graph->GetTextureDesc(texture)
            : nullptr;
    }

    const RHIBufferDesc* RenderGraphBuilder::GetBufferDesc(
        RGBufferHandle buffer) const
    {
        return m_impl && m_impl->graph
            ? m_impl->graph->GetBufferDesc(buffer)
            : nullptr;
    }

    void RenderGraphBuilder::SetExportState(
        RGTextureHandle texture,
        RHIResourceState finalState)
    {
        if (m_impl && m_impl->graph)
            m_impl->graph->SetExportState(texture, finalState);
    }

    void RenderGraphBuilder::SetExportState(
        RGBufferHandle buffer,
        RHIResourceState finalState)
    {
        if (m_impl && m_impl->graph)
            m_impl->graph->SetExportState(buffer, finalState);
    }

    void RenderGraphBuilder::SetExportAccess(
        RGTextureHandle texture,
        const RHIAccessSnapshot& finalAccess)
    {
        if (m_impl && m_impl->graph)
            m_impl->graph->SetExportAccess(texture, finalAccess);
    }

    void RenderGraphBuilder::SetExportAccess(
        RGBufferHandle buffer,
        const RHIAccessSnapshot& finalAccess)
    {
        if (m_impl && m_impl->graph)
            m_impl->graph->SetExportAccess(buffer, finalAccess);
    }

    RGTextureHandle RenderGraphBuilder::Read(RGTextureHandle texture, RHIShaderStage stages)
    {
        return Read(texture, RHIResourceState::ShaderResource, stages);
    }

    RGTextureHandle RenderGraphBuilder::Read(RGTextureHandle texture,
                                             RHIResourceState state,
                                             RHIShaderStage stages)
    {
        if (!m_impl || !m_impl->pass || !texture.IsValid())
            return {};
        if (!m_impl->Owns(texture))
        {
            m_impl->RecordInvalidUsage(ResourceType::Texture, RGAccessType::Read);
            return {};
        }

        ResourceUsage usage;
        usage.type = ResourceType::Texture;
        usage.index = texture.index;
        usage.desiredState = state;
        usage.desiredAccess = MakeRHIAccessSnapshot(
            state,
            stages,
            GetPhysicalDomain(
                m_impl->capabilities,
                m_impl->pass->type,
                m_impl->pass->queueAffinity,
                m_impl->queueExecutionMode));
        usage.logicalAccess = MakeRGAccessDesc(state, stages);
        usage.access = RGAccessType::Read;
        usage.stages = stages;  // Use the stages parameter for fine-grained barrier optimization
        usage.hasSubresourceRange = texture.hasSubresourceRange;
        if (texture.hasSubresourceRange)
            usage.subresourceRange = texture.subresourceRange;
        m_impl->pass->usages.push_back(usage);
        if (m_impl->compatibilityStateProjectionCount)
            ++*m_impl->compatibilityStateProjectionCount;
        return texture;
    }

    RGTextureHandle RenderGraphBuilder::Read(
        RGTextureHandle texture,
        const RHIAccessSnapshot& access)
    {
        if (!m_impl || !m_impl->pass || !texture.IsValid())
            return {};
        if (!m_impl->Owns(texture))
        {
            m_impl->RecordInvalidUsage(ResourceType::Texture, RGAccessType::Read);
            return {};
        }

        ResourceUsage usage;
        usage.type = ResourceType::Texture;
        usage.index = texture.index;
        usage.desiredState = ProjectRHIResourceState(access);
        usage.desiredAccess = access;
        usage.logicalAccess = ToLogicalAccess(
            access, GetDefaultShaderStages(m_impl->pass->type));
        usage.access = RGAccessType::Read;
        usage.stages = GetDefaultShaderStages(m_impl->pass->type);
        usage.hasSubresourceRange = texture.hasSubresourceRange;
        if (texture.hasSubresourceRange)
            usage.subresourceRange = texture.subresourceRange;
        m_impl->pass->usages.push_back(usage);
        return texture;
    }

    RGBufferHandle RenderGraphBuilder::Read(RGBufferHandle buffer, RHIShaderStage stages)
    {
        return Read(buffer, RHIResourceState::ShaderResource, stages);
    }

    RGBufferHandle RenderGraphBuilder::Read(RGBufferHandle buffer,
                                            RHIResourceState state,
                                            RHIShaderStage stages)
    {
        if (!m_impl || !m_impl->pass || !buffer.IsValid())
            return {};
        if (!m_impl->Owns(buffer))
        {
            m_impl->RecordInvalidUsage(ResourceType::Buffer, RGAccessType::Read);
            return {};
        }

        ResourceUsage usage;
        usage.type = ResourceType::Buffer;
        usage.index = buffer.index;
        usage.desiredState = state;
        usage.desiredAccess = MakeRHIAccessSnapshot(
            state,
            stages,
            GetPhysicalDomain(
                m_impl->capabilities,
                m_impl->pass->type,
                m_impl->pass->queueAffinity,
                m_impl->queueExecutionMode));
        usage.logicalAccess = MakeRGAccessDesc(state, stages);
        usage.access = RGAccessType::Read;
        usage.stages = stages;  // Use the stages parameter for fine-grained barrier optimization
        usage.hasRange = buffer.hasRange;
        if (buffer.hasRange)
        {
            usage.offset = buffer.rangeOffset;
            usage.size = buffer.rangeSize;
        }
        m_impl->pass->usages.push_back(usage);
        if (m_impl->compatibilityStateProjectionCount)
            ++*m_impl->compatibilityStateProjectionCount;
        return buffer;
    }

    RGBufferHandle RenderGraphBuilder::Read(
        RGBufferHandle buffer,
        const RHIAccessSnapshot& access)
    {
        if (!m_impl || !m_impl->pass || !buffer.IsValid())
            return {};
        if (!m_impl->Owns(buffer))
        {
            m_impl->RecordInvalidUsage(ResourceType::Buffer, RGAccessType::Read);
            return {};
        }

        ResourceUsage usage;
        usage.type = ResourceType::Buffer;
        usage.index = buffer.index;
        usage.desiredState = ProjectRHIResourceState(access);
        usage.desiredAccess = access;
        usage.logicalAccess = ToLogicalAccess(
            access, GetDefaultShaderStages(m_impl->pass->type));
        usage.access = RGAccessType::Read;
        usage.stages = GetDefaultShaderStages(m_impl->pass->type);
        usage.hasRange = buffer.hasRange;
        if (buffer.hasRange)
        {
            usage.offset = buffer.rangeOffset;
            usage.size = buffer.rangeSize;
        }
        m_impl->pass->usages.push_back(usage);
        return buffer;
    }

    RGTextureHandle RenderGraphBuilder::Write(
        RGTextureHandle texture,
        RHIResourceState state,
        RHIDiscardIntent discardIntent)
    {
        if (!m_impl || !m_impl->pass || !texture.IsValid())
            return {};
        if (!m_impl->Owns(texture))
        {
            m_impl->RecordInvalidUsage(ResourceType::Texture, RGAccessType::Write);
            return {};
        }

        ResourceUsage usage;
        usage.type = ResourceType::Texture;
        usage.index = texture.index;
        usage.desiredState = state;
        usage.stages = GetDefaultShaderStages(m_impl->pass->type);
        usage.desiredAccess = MakeRHIAccessSnapshot(
            state,
            usage.stages,
            GetPhysicalDomain(
                m_impl->capabilities,
                m_impl->pass->type,
                m_impl->pass->queueAffinity,
                m_impl->queueExecutionMode));
        usage.logicalAccess = MakeRGAccessDesc(
            state, usage.stages, discardIntent);
        usage.access = RGAccessType::Write;
        usage.discardIntent = discardIntent;
        usage.hasSubresourceRange = texture.hasSubresourceRange;
        if (texture.hasSubresourceRange)
            usage.subresourceRange = texture.subresourceRange;
        m_impl->pass->usages.push_back(usage);
        if (m_impl->compatibilityStateProjectionCount)
            ++*m_impl->compatibilityStateProjectionCount;
        return texture;
    }

    RGTextureHandle RenderGraphBuilder::Write(
        RGTextureHandle texture,
        const RHIAccessSnapshot& access,
        RHIDiscardIntent discardIntent)
    {
        if (!m_impl || !m_impl->pass || !texture.IsValid())
            return {};
        if (!m_impl->Owns(texture))
        {
            m_impl->RecordInvalidUsage(ResourceType::Texture, RGAccessType::Write);
            return {};
        }

        ResourceUsage usage;
        usage.type = ResourceType::Texture;
        usage.index = texture.index;
        usage.desiredState = ProjectRHIResourceState(access);
        usage.desiredAccess = access;
        usage.logicalAccess = ToLogicalAccess(
            access,
            GetDefaultShaderStages(m_impl->pass->type),
            discardIntent);
        usage.access = RGAccessType::Write;
        usage.discardIntent = discardIntent;
        usage.stages = GetDefaultShaderStages(m_impl->pass->type);
        usage.hasSubresourceRange = texture.hasSubresourceRange;
        if (texture.hasSubresourceRange)
            usage.subresourceRange = texture.subresourceRange;
        m_impl->pass->usages.push_back(usage);
        return texture;
    }

    RGBufferHandle RenderGraphBuilder::Write(
        RGBufferHandle buffer,
        RHIResourceState state,
        RHIDiscardIntent discardIntent)
    {
        if (!m_impl || !m_impl->pass || !buffer.IsValid())
            return {};
        if (!m_impl->Owns(buffer))
        {
            m_impl->RecordInvalidUsage(ResourceType::Buffer, RGAccessType::Write);
            return {};
        }

        ResourceUsage usage{};
        usage.type = ResourceType::Buffer;
        usage.index = buffer.index;
        usage.desiredState = state;
        usage.stages = GetDefaultShaderStages(m_impl->pass->type);
        usage.desiredAccess = MakeRHIAccessSnapshot(
            state,
            usage.stages,
            GetPhysicalDomain(
                m_impl->capabilities,
                m_impl->pass->type,
                m_impl->pass->queueAffinity,
                m_impl->queueExecutionMode));
        usage.logicalAccess = MakeRGAccessDesc(
            state, usage.stages, discardIntent);
        usage.access = RGAccessType::Write;
        usage.discardIntent = discardIntent;
        usage.hasRange = buffer.hasRange;
        if (buffer.hasRange)
        {
            usage.offset = buffer.rangeOffset;
            usage.size = buffer.rangeSize;
        }
        m_impl->pass->usages.push_back(usage);
        if (m_impl->compatibilityStateProjectionCount)
            ++*m_impl->compatibilityStateProjectionCount;
        return buffer;
    }

    RGBufferHandle RenderGraphBuilder::Write(
        RGBufferHandle buffer,
        const RHIAccessSnapshot& access,
        RHIDiscardIntent discardIntent)
    {
        if (!m_impl || !m_impl->pass || !buffer.IsValid())
            return {};
        if (!m_impl->Owns(buffer))
        {
            m_impl->RecordInvalidUsage(ResourceType::Buffer, RGAccessType::Write);
            return {};
        }

        ResourceUsage usage;
        usage.type = ResourceType::Buffer;
        usage.index = buffer.index;
        usage.desiredState = ProjectRHIResourceState(access);
        usage.desiredAccess = access;
        usage.logicalAccess = ToLogicalAccess(
            access,
            GetDefaultShaderStages(m_impl->pass->type),
            discardIntent);
        usage.access = RGAccessType::Write;
        usage.discardIntent = discardIntent;
        usage.stages = GetDefaultShaderStages(m_impl->pass->type);
        usage.hasRange = buffer.hasRange;
        if (buffer.hasRange)
        {
            usage.offset = buffer.rangeOffset;
            usage.size = buffer.rangeSize;
        }
        m_impl->pass->usages.push_back(usage);
        return buffer;
    }
    RGTextureHandle RenderGraphBuilder::ReadWrite(RGTextureHandle texture)
    {
        if (m_impl && m_impl->compatibilityStateProjectionCount)
            ++*m_impl->compatibilityStateProjectionCount;
        const RHIShaderStage stages = m_impl && m_impl->pass
            ? GetDefaultShaderStages(m_impl->pass->type)
            : RHIShaderStage::AllGraphics;
        const GPUQueueDomain domain = m_impl && m_impl->pass
            ? GetPhysicalDomain(
                m_impl->capabilities,
                m_impl->pass->type,
                m_impl->pass->queueAffinity,
                m_impl->queueExecutionMode)
            : GPUQueueDomain::Graphics;
        return ReadWrite(texture, MakeRHIAccessSnapshot(
            RHIResourceState::UnorderedAccess, stages, domain));
    }

    RGTextureHandle RenderGraphBuilder::ReadWrite(
        RGTextureHandle texture,
        const RHIAccessSnapshot& access)
    {
        if (!m_impl || !m_impl->pass || !texture.IsValid())
            return {};
        if (!m_impl->Owns(texture))
        {
            m_impl->RecordInvalidUsage(ResourceType::Texture, RGAccessType::ReadWrite);
            return {};
        }
        ResourceUsage usage;
        usage.type = ResourceType::Texture;
        usage.index = texture.index;
        usage.desiredState = ProjectRHIResourceState(access);
        usage.desiredAccess = access;
        usage.logicalAccess = ToLogicalAccess(
            access, GetDefaultShaderStages(m_impl->pass->type));
        usage.access = RGAccessType::ReadWrite;
        usage.stages = GetDefaultShaderStages(m_impl->pass->type);
        usage.hasSubresourceRange = texture.hasSubresourceRange;
        if (texture.hasSubresourceRange)
            usage.subresourceRange = texture.subresourceRange;
        m_impl->pass->usages.push_back(usage);
        return texture;
    }
    RGBufferHandle RenderGraphBuilder::ReadWrite(RGBufferHandle buffer)
    {
        if (m_impl && m_impl->compatibilityStateProjectionCount)
            ++*m_impl->compatibilityStateProjectionCount;
        const RHIShaderStage stages = m_impl && m_impl->pass
            ? GetDefaultShaderStages(m_impl->pass->type)
            : RHIShaderStage::AllGraphics;
        const GPUQueueDomain domain = m_impl && m_impl->pass
            ? GetPhysicalDomain(
                m_impl->capabilities,
                m_impl->pass->type,
                m_impl->pass->queueAffinity,
                m_impl->queueExecutionMode)
            : GPUQueueDomain::Graphics;
        return ReadWrite(buffer, MakeRHIAccessSnapshot(
            RHIResourceState::UnorderedAccess, stages, domain));
    }

    RGBufferHandle RenderGraphBuilder::ReadWrite(
        RGBufferHandle buffer,
        const RHIAccessSnapshot& access)
    {
        if (!m_impl || !m_impl->pass || !buffer.IsValid())
            return {};
        if (!m_impl->Owns(buffer))
        {
            m_impl->RecordInvalidUsage(ResourceType::Buffer, RGAccessType::ReadWrite);
            return {};
        }
        ResourceUsage usage;
        usage.type = ResourceType::Buffer;
        usage.index = buffer.index;
        usage.desiredState = ProjectRHIResourceState(access);
        usage.desiredAccess = access;
        usage.logicalAccess = ToLogicalAccess(
            access, GetDefaultShaderStages(m_impl->pass->type));
        usage.access = RGAccessType::ReadWrite;
        usage.stages = GetDefaultShaderStages(m_impl->pass->type);
        usage.hasRange = buffer.hasRange;
        if (buffer.hasRange)
        {
            usage.offset = buffer.rangeOffset;
            usage.size = buffer.rangeSize;
        }
        m_impl->pass->usages.push_back(usage);
        return buffer;
    }

    RGTextureHandle RenderGraphBuilder::Read(
        RGTextureHandle texture,
        const RGAccessDesc& access)
    {
        const RGTextureHandle result = Read(
            texture, ToPhysicalAccess(access, GPUQueueDomain::Graphics));
        if (result.IsValid() && m_impl && m_impl->pass &&
            !m_impl->pass->usages.empty())
        {
            ResourceUsage& usage = m_impl->pass->usages.back();
            usage.logicalAccess = access;
            usage.stages = access.shaderStages;
        }
        return result;
    }

    RGBufferHandle RenderGraphBuilder::Read(
        RGBufferHandle buffer,
        const RGAccessDesc& access)
    {
        const RGBufferHandle result = Read(
            buffer, ToPhysicalAccess(access, GPUQueueDomain::Graphics));
        if (result.IsValid() && m_impl && m_impl->pass &&
            !m_impl->pass->usages.empty())
        {
            ResourceUsage& usage = m_impl->pass->usages.back();
            usage.logicalAccess = access;
            usage.stages = access.shaderStages;
        }
        return result;
    }

    RGTextureHandle RenderGraphBuilder::Write(
        RGTextureHandle texture,
        const RGAccessDesc& access)
    {
        const RGTextureHandle result = Write(
            texture,
            ToPhysicalAccess(access, GPUQueueDomain::Graphics),
            access.discardIntent);
        if (result.IsValid() && m_impl && m_impl->pass &&
            !m_impl->pass->usages.empty())
        {
            ResourceUsage& usage = m_impl->pass->usages.back();
            usage.logicalAccess = access;
            usage.stages = access.shaderStages;
        }
        return result;
    }

    RGBufferHandle RenderGraphBuilder::Write(
        RGBufferHandle buffer,
        const RGAccessDesc& access)
    {
        const RGBufferHandle result = Write(
            buffer,
            ToPhysicalAccess(access, GPUQueueDomain::Graphics),
            access.discardIntent);
        if (result.IsValid() && m_impl && m_impl->pass &&
            !m_impl->pass->usages.empty())
        {
            ResourceUsage& usage = m_impl->pass->usages.back();
            usage.logicalAccess = access;
            usage.stages = access.shaderStages;
        }
        return result;
    }

    RGTextureViewHandle RenderGraphBuilder::Read(
        RGTextureViewHandle view,
        const RGAccessDesc& access)
    {
        if (!m_impl || !m_impl->textureViews || !m_impl->Owns(view) ||
            view.index >= m_impl->textureViews->size())
        {
            if (m_impl)
                m_impl->RecordInvalidUsage(
                    ResourceType::Texture, RGAccessType::Read);
            return {};
        }

        const TextureViewResource& declaredView =
            (*m_impl->textureViews)[view.index];
        RGTextureHandle texture = declaredView.texture;
        texture.hasSubresourceRange = true;
        texture.subresourceRange = declaredView.desc.subresourceRange;
        if (!Read(texture, access).IsValid())
            return {};
        return view;
    }

    RGTextureViewHandle RenderGraphBuilder::Write(
        RGTextureViewHandle view,
        const RGAccessDesc& access)
    {
        if (!m_impl || !m_impl->textureViews || !m_impl->Owns(view) ||
            view.index >= m_impl->textureViews->size())
        {
            if (m_impl)
                m_impl->RecordInvalidUsage(
                    ResourceType::Texture, RGAccessType::Write);
            return {};
        }

        const TextureViewResource& declaredView =
            (*m_impl->textureViews)[view.index];
        RGTextureHandle texture = declaredView.texture;
        texture.hasSubresourceRange = true;
        texture.subresourceRange = declaredView.desc.subresourceRange;
        if (!Write(texture, access).IsValid())
            return {};
        return view;
    }

    RGTextureHandle RenderGraphBuilder::ReadWrite(
        RGTextureHandle texture,
        const RGAccessDesc& access)
    {
        const RGTextureHandle result = ReadWrite(
            texture, ToPhysicalAccess(access, GPUQueueDomain::Graphics));
        if (result.IsValid() && m_impl && m_impl->pass &&
            !m_impl->pass->usages.empty())
        {
            ResourceUsage& usage = m_impl->pass->usages.back();
            usage.logicalAccess = access;
            usage.discardIntent = access.discardIntent;
            usage.stages = access.shaderStages;
        }
        return result;
    }

    RGTextureViewHandle RenderGraphBuilder::ReadWrite(
        RGTextureViewHandle view,
        const RGAccessDesc& access)
    {
        if (!m_impl || !m_impl->textureViews || !m_impl->Owns(view) ||
            view.index >= m_impl->textureViews->size())
        {
            if (m_impl)
                m_impl->RecordInvalidUsage(
                    ResourceType::Texture, RGAccessType::ReadWrite);
            return {};
        }

        const TextureViewResource& declaredView =
            (*m_impl->textureViews)[view.index];
        RGTextureHandle texture = declaredView.texture;
        texture.hasSubresourceRange = true;
        texture.subresourceRange = declaredView.desc.subresourceRange;
        if (!ReadWrite(texture, access).IsValid())
            return {};
        return view;
    }

    RGBufferHandle RenderGraphBuilder::ReadWrite(
        RGBufferHandle buffer,
        const RGAccessDesc& access)
    {
        const RGBufferHandle result = ReadWrite(
            buffer, ToPhysicalAccess(access, GPUQueueDomain::Graphics));
        if (result.IsValid() && m_impl && m_impl->pass &&
            !m_impl->pass->usages.empty())
        {
            ResourceUsage& usage = m_impl->pass->usages.back();
            usage.logicalAccess = access;
            usage.discardIntent = access.discardIntent;
            usage.stages = access.shaderStages;
        }
        return result;
    }

    RGTextureHandle RenderGraphBuilder::ReadMip(RGTextureHandle texture, uint32 mipLevel)
    {
        RGTextureHandle handle = texture;
        handle.hasSubresourceRange = true;
        handle.subresourceRange = RHISubresourceRange::Mip(mipLevel);
        return Read(handle);
    }

    RGTextureHandle RenderGraphBuilder::WriteMip(RGTextureHandle texture, uint32 mipLevel)
    {
        RGTextureHandle handle = texture;
        handle.hasSubresourceRange = true;
        handle.subresourceRange = RHISubresourceRange::Mip(mipLevel);
        return Write(handle, RHIResourceState::RenderTarget);
    }

    void RenderGraphBuilder::SetDepthStencil(RGTextureHandle texture, bool depthWrite, bool stencilWrite)
    {
        (void)stencilWrite;
        Write(texture, depthWrite ? RHIResourceState::DepthWrite : RHIResourceState::DepthRead);
    }

    RGTextureViewHandle RenderGraphBuilder::CreateTextureView(
        RGTextureHandle texture,
        const RHITextureViewDesc& desc)
    {
        if (!m_impl || !m_impl->graph || !m_impl->Owns(texture))
            return {};
        return m_impl->graph->CreateTextureView(texture, desc);
    }

    void RenderGraphBuilder::DeclareNoWork()
    {
        if (m_impl && m_impl->pass)
            m_impl->pass->declaredNoWork = true;
    }

    bool RenderGraphBuilder::RetainSubmissionResource(
        Ref<RefCounted> resource)
    {
        if (!m_impl || !m_impl->executionResources || !resource)
            return false;
        m_impl->executionResources->push_back(std::move(resource));
        return true;
    }

    void RenderGraph::CompilePlanInternal()
    {
        for (Pass& pass : m_impl->passes)
        {
            const GPUQueueDomain physicalDomain = GetPhysicalDomain(
                m_impl->hasCapabilitySnapshot
                    ? &m_impl->capabilitySnapshot
                    : nullptr,
                pass.type,
                pass.queueAffinity,
                m_impl->queueExecutionMode);
            pass.plannedExecutionQueue =
                GetPlannedExecutionQueue(physicalDomain);
            for (ResourceUsage& usage : pass.usages)
            {
                usage.desiredAccess.executionScope =
                    usage.logicalAccess.executionScope;
                usage.desiredAccess.memoryAccess =
                    usage.logicalAccess.memoryAccess;
                usage.desiredAccess.layout = usage.logicalAccess.layout;
                usage.desiredAccess.domain = physicalDomain;
                usage.desiredState =
                    ProjectRHIResourceState(usage.desiredAccess);
                usage.discardIntent = usage.logicalAccess.discardIntent;
                usage.stages = usage.logicalAccess.shaderStages;
            }
        }
        CompileRenderGraph(*m_impl);
    }

    void RenderGraph::CompilePlanInternal(
        const RenderGraphCompileOptions& options)
    {
        m_impl->queueExecutionMode =
            options.queuePolicy == RGQueuePolicy::PreferMultiQueue
                ? QueueExecutionMode::MultiQueue
                : QueueExecutionMode::GraphicsOnly;
        m_impl->capabilitySnapshot = options.capabilities;
        m_impl->hasCapabilitySnapshot = options.hasCapabilitySnapshot;
        m_impl->memoryAliasingRequested = options.enableMemoryAliasing;
        m_impl->enableMemoryAliasing =
            options.enableMemoryAliasing &&
            options.hasCapabilitySnapshot &&
            options.capabilities.supportsExplicitAliasingBarriers;
        m_impl->parallelRecordingEnabled =
            options.enableParallelRecording;
        m_impl->canonicalizeTransientPoolAccess =
            options.canonicalizeTransientPoolAccess;
        CompilePlanInternal();
    }

    bool RenderGraph::FinalizeInternal(
        const RenderGraphCompileOptions& options)
    {
        CompilePlanInternal(options);
        m_impl->stats.requestedQueuePolicy = options.queuePolicy;
        m_impl->stats.finalQueuePolicy =
            m_impl->queueExecutionMode == QueueExecutionMode::MultiQueue
                ? RGQueuePolicy::PreferMultiQueue
                : RGQueuePolicy::GraphicsOnly;
        m_impl->stats.queueFallbackReason.clear();
        if (options.queuePolicy == RGQueuePolicy::PreferMultiQueue &&
            m_impl->stats.finalQueuePolicy == RGQueuePolicy::GraphicsOnly)
        {
            if (!options.hasCapabilitySnapshot)
            {
                m_impl->stats.queueFallbackReason =
                    "Missing RHI capability snapshot";
            }
            else if (!options.capabilities.supportsQueueSubmissionPlan)
            {
                m_impl->stats.queueFallbackReason =
                    "RHI queue submission plans are unsupported";
            }
            else
            {
                m_impl->stats.queueFallbackReason =
                    "Queue solver found no physical non-Graphics work";
            }
        }
        return m_impl->stats.compileValid;
    }

    RenderGraphExecution RenderGraph::PrepareExecutionInternal(
        const RenderGraphExecutionEnvironment& environment)
    {
        RenderGraphExecution execution;
        const auto captureExecutionTelemetry = [&]()
        {
            if (environment.transientResourcePool)
            {
                m_impl->executionPoolStats =
                    environment.transientResourcePool->GetStats();
            }
            if (environment.device)
            {
                m_impl->executionDescriptorDiagnostics =
                    environment.device->GetDescriptorDiagnostics();
            }
        };
        if (!m_impl->stats.compileValid || !environment.device ||
            m_impl->runtimeState == RenderGraphRuntimeState::Transferred)
        {
            captureExecutionTelemetry();
            return execution;
        }

        const RHICapabilities& runtimeCapabilities =
            environment.device->GetCapabilities();
        const RHIQueueTopology& runtimeTopology =
            runtimeCapabilities.queueTopology;
        const RHIQueueTopology& compiledTopology =
            m_impl->capabilitySnapshot.queueTopology;
        if (m_impl->hasCapabilitySnapshot &&
            (runtimeCapabilities.supportsQueueSubmissionPlan !=
                 m_impl->capabilitySnapshot.supportsQueueSubmissionPlan ||
             runtimeTopology.completionMode !=
                 compiledTopology.completionMode ||
             runtimeTopology.logicalQueueDomains !=
                 compiledTopology.logicalQueueDomains ||
             runtimeTopology.activeDomainCount !=
                 compiledTopology.activeDomainCount))
        {
            RVX_CORE_ERROR(
                "RenderGraph execution rejected a device capability snapshot mismatch");
            captureExecutionTelemetry();
            return execution;
        }

        m_impl->device = environment.device;
        m_impl->transientResourcePool = environment.transientResourcePool;
        m_impl->passTimestampRecorder = environment.passTimestampRecorder;
        if (m_impl->queueExecutionMode == QueueExecutionMode::MultiQueue)
        {
            if (m_impl->passTimestampRecorder != nullptr)
            {
                m_impl->passTimestampRecorder->AbortExactGraphicsExecution(
                    "Per-pass timestamp qualification does not support MultiQueue execution.");
                captureExecutionTelemetry();
                m_impl->device = nullptr;
                m_impl->transientResourcePool = nullptr;
                m_impl->passTimestampRecorder = nullptr;
                return execution;
            }
            RecordedQueueSubmission submission;
            if (!RecordQueueSubmissionInternal(submission))
            {
                captureExecutionTelemetry();
                m_impl->device = nullptr;
                m_impl->transientResourcePool = nullptr;
                m_impl->passTimestampRecorder = nullptr;
                return execution;
            }
            execution = TakeExecutionInternal(std::move(submission));
        }
        else
        {
            if (!environment.graphicsContext)
            {
                if (m_impl->passTimestampRecorder != nullptr)
                {
                    m_impl->passTimestampRecorder->AbortExactGraphicsExecution(
                        "Per-pass timestamp qualification requires a Graphics command context.");
                }
                captureExecutionTelemetry();
                m_impl->device = nullptr;
                m_impl->transientResourcePool = nullptr;
                m_impl->passTimestampRecorder = nullptr;
                return execution;
            }
            RecordGraphicsPlanInternal(*environment.graphicsContext);
            execution = TakeExecutionInternal();
        }
        captureExecutionTelemetry();
        m_impl->device = nullptr;
        m_impl->transientResourcePool = nullptr;
        m_impl->passTimestampRecorder = nullptr;
        return execution;
    }

    void RenderGraph::RecordGraphicsPlanInternal(
        RHICommandContext& ctx)
    {
        ExecuteRenderGraph(*m_impl, ctx);
    }

    bool RenderGraph::RecordQueueSubmissionInternal(
        RecordedQueueSubmission& submission)
    {
        return RecordRenderGraphQueueSubmission(*m_impl, submission);
    }

    RenderGraphExecution RenderGraph::TakeExecutionInternal()
    {
        RenderGraphExecution execution;
        if (m_impl->runtimeState != RenderGraphRuntimeState::Recorded)
        {
            return execution;
        }

        execution.Prepare();
        for (auto& observer : m_impl->executionObservers)
            execution.RetainTerminalObserver(std::move(observer));
        m_impl->executionObservers.clear();
        if (m_impl->passTimestampRecorder != nullptr)
        {
            std::shared_ptr<IRenderGraphExecutionTerminalObserver> observer =
                m_impl->passTimestampRecorder
                    ->SealExecutionTerminalObserver();
            if (observer)
                execution.RetainTerminalObserver(std::move(observer));
        }
        for (uint32 index = 0; index < m_impl->textures.size(); ++index)
        {
            TextureResource& texture = m_impl->textures[index];
            if (texture.pooledLease)
            {
                execution.AddTextureLease(
                    std::move(*texture.pooledLease),
                    GetRealizedAccess(RGTextureHandle{
                        index,
                        false,
                        RHISubresourceRange::All(),
                        m_impl->graphIdentity,
                        m_impl->recordingGeneration}));
                texture.pooledLease.reset();
            }
            if (texture.strongBinding)
            {
                execution.RetainTexture(std::move(texture.strongBinding));
            }
            texture.binding = RGPhysicalBinding::Unrealized;
        }
        for (uint32 index = 0; index < m_impl->buffers.size(); ++index)
        {
            BufferResource& buffer = m_impl->buffers[index];
            if (buffer.pooledLease)
            {
                execution.AddBufferLease(
                    std::move(*buffer.pooledLease),
                    GetRealizedAccess(RGBufferHandle{
                        index,
                        false,
                        0,
                        RVX_WHOLE_SIZE,
                        m_impl->graphIdentity,
                        m_impl->recordingGeneration}));
                buffer.pooledLease.reset();
            }
            if (buffer.strongBinding)
            {
                execution.RetainBuffer(std::move(buffer.strongBinding));
            }
            buffer.binding = RGPhysicalBinding::Unrealized;
        }
        for (TransientHeap& heap : m_impl->transientHeaps)
        {
            if (heap.heap)
                execution.RetainHeap(std::move(heap.heap));
        }
        for (TextureViewResource& view : m_impl->textureViews)
        {
            if (view.realizedView)
            {
                execution.RetainResource(
                    Ref<RefCounted>(std::move(view.realizedView)));
            }
        }
        for (Ref<RefCounted>& resource : m_impl->executionResources)
        {
            if (resource)
                execution.RetainResource(std::move(resource));
        }
        m_impl->executionResources.clear();
        m_impl->ForgetConstantPage();
        for (auto& owner : m_impl->importedResourceOwners)
            execution.RetainResource(std::move(owner));
        m_impl->importedResourceOwners.clear();
        if (!execution.MarkRecorded())
            return {};
        m_impl->runtimeState = RenderGraphRuntimeState::Transferred;
        return execution;
    }

    RenderGraphExecution RenderGraph::TakeExecutionInternal(
        RecordedQueueSubmission&& submission)
    {
        RenderGraphExecution execution = TakeExecutionInternal();
        if (!execution)
            return execution;
        execution.SetQueueSubmission(
            std::move(submission.plan),
            std::move(submission.ownedContexts));
        return execution;
    }

    const RenderGraph::CompileStats& RenderGraph::GetCompileStats() const
    {
        return m_impl->stats;
    }

    const std::vector<std::string>& RenderGraph::GetCompileDiagnostics() const
    {
        return m_impl->compileDiagnostics;
    }

    RenderGraph::SubmissionPlan RenderGraph::GetSubmissionPlan() const
    {
        return BuildRenderGraphSubmissionPlan(*m_impl);
    }

    RenderGraph::Diagnostics RenderGraph::GetDiagnostics() const
    {
        Diagnostics diagnostics;
        diagnostics.compileStats = m_impl->stats;
        diagnostics.execution.physicalRealizationCount =
            m_impl->stats.physicalRealizationCount;
        diagnostics.execution.partialRollbackCount =
            m_impl->stats.partialRealizationRollbackCount;
        diagnostics.execution.recordingTextureLeases =
            m_impl->executionPoolStats.recordingTextureLeases;
        diagnostics.execution.recordingBufferLeases =
            m_impl->executionPoolStats.recordingBufferLeases;
        diagnostics.execution.inFlightTextureLeases =
            m_impl->executionPoolStats.inFlightTextureLeases;
        diagnostics.execution.inFlightBufferLeases =
            m_impl->executionPoolStats.inFlightBufferLeases;
        diagnostics.execution.leaseCommitCount =
            m_impl->executionPoolStats.leaseCommitCount;
        diagnostics.execution.leaseAbortCount =
            m_impl->executionPoolStats.leaseAbortCount;
        diagnostics.execution.leaseDeviceLostCount =
            m_impl->executionPoolStats.leaseDeviceLostCount;
        diagnostics.execution.leaseValidationFailureCount =
            m_impl->executionPoolStats.leaseValidationFailureCount;
        diagnostics.execution.transientViewCount =
            m_impl->executionPoolStats.textureViewCount;
        diagnostics.execution.transientViewCreationFailures =
            m_impl->executionPoolStats.textureViewCreationFailureCount;
        diagnostics.execution.descriptors =
            m_impl->executionDescriptorDiagnostics;
        diagnostics.executionOrder = m_impl->executionOrder;

        diagnostics.passes = BuildRenderGraphPassDiagnostics(*m_impl);
        SubmissionPlan submissionPlan = BuildRenderGraphSubmissionPlan(*m_impl);
        diagnostics.plannedQueueBatches = std::move(submissionPlan.queueBatches);
        diagnostics.plannedQueueSyncs = std::move(submissionPlan.queueSyncs);
        diagnostics.plannedQueueBatchCount = submissionPlan.queueBatchCount;
        diagnostics.plannedDependencyLevelCount = submissionPlan.dependencyLevelCount;
        diagnostics.plannedAsyncOverlapCandidateLevelCount = submissionPlan.asyncOverlapCandidateLevelCount;
        diagnostics.plannedComputeBatchCount = submissionPlan.computeBatchCount;
        diagnostics.plannedCopyBatchCount = submissionPlan.copyBatchCount;
        diagnostics.plannedQueueSyncCount = submissionPlan.queueSyncCount;
        diagnostics.plannedCrossQueueSyncCount = submissionPlan.crossQueueSyncCount;
        diagnostics.plannedTerminalGraphicsBatchIndex =
            submissionPlan.terminalGraphicsBatchIndex;

        std::vector<uint32> executedPassIndices;
        executedPassIndices.reserve(diagnostics.passes.size());
        for (const PassDiagnostic& pass : diagnostics.passes)
        {
            if (pass.executedLastRun && pass.executionSerial != RVX_INVALID_INDEX)
            {
                executedPassIndices.push_back(pass.index);
            }
        }
        std::sort(
            executedPassIndices.begin(),
            executedPassIndices.end(),
            [&](uint32 lhs, uint32 rhs)
            {
                return diagnostics.passes[lhs].executionSerial < diagnostics.passes[rhs].executionSerial;
            });

        for (uint32 passIndex : executedPassIndices)
        {
            const PassDiagnostic& pass = diagnostics.passes[passIndex];
            if (diagnostics.queueBatches.empty() ||
                diagnostics.queueBatches.back().queue != pass.executionQueue ||
                diagnostics.queueBatches.back().lastExecutionSerial + 1u != pass.executionSerial)
            {
                QueueBatchDiagnostic batch;
                batch.batchIndex = static_cast<uint32>(diagnostics.queueBatches.size());
                batch.queue = pass.executionQueue;
                batch.firstExecutionSerial = pass.executionSerial;
                batch.lastExecutionSerial = pass.executionSerial;
                diagnostics.queueBatches.push_back(std::move(batch));
            }

            QueueBatchDiagnostic& batch = diagnostics.queueBatches.back();
            batch.lastExecutionSerial = pass.executionSerial;
            batch.cpuDurationNanoseconds += pass.cpuDurationNanoseconds;
            batch.passIndices.push_back(pass.index);
        }

        diagnostics.actualQueueBatchCount = static_cast<uint32>(diagnostics.queueBatches.size());
        if (!diagnostics.queueBatches.empty())
        {
            for (size_t batchIndex = 1; batchIndex < diagnostics.queueBatches.size(); ++batchIndex)
            {
                if (diagnostics.queueBatches[batchIndex - 1].queue != diagnostics.queueBatches[batchIndex].queue)
                {
                    diagnostics.actualQueueSwitchCount++;
                }
            }
        }

        diagnostics.queueSyncs.reserve(m_impl->lastQueueSyncs.size());
        for (uint32 syncIndex = 0; syncIndex < m_impl->lastQueueSyncs.size(); ++syncIndex)
        {
            const RenderGraphImpl::QueueSyncPoint& syncPoint = m_impl->lastQueueSyncs[syncIndex];
            QueueSyncDiagnostic syncDiagnostic;
            syncDiagnostic.syncIndex = syncIndex;
            syncDiagnostic.sourceQueue = syncPoint.sourceQueue;
            syncDiagnostic.targetQueue = syncPoint.targetQueue;
            syncDiagnostic.reason = syncPoint.reason;
            syncDiagnostic.fenceValue = syncPoint.fenceValue;
            syncDiagnostic.sourcePassIndex = syncPoint.sourcePassIndex;
            syncDiagnostic.targetPassIndex = syncPoint.targetPassIndex;
            diagnostics.queueSyncs.push_back(syncDiagnostic);
        }
        diagnostics.actualQueueSyncCount = static_cast<uint32>(diagnostics.queueSyncs.size());
        for (const QueueSyncDiagnostic& sync : diagnostics.queueSyncs)
        {
            if (sync.reason == DiagnosticSyncReason::CrossQueueDependency)
            {
                diagnostics.actualCrossQueueSyncCount++;
            }
        }
        for (QueueSyncDiagnostic& actualSync : diagnostics.queueSyncs)
        {
            if (actualSync.reason == DiagnosticSyncReason::FinalQueueJoin)
            {
                diagnostics.actualConservativeFinalJoinCount++;
            }

            auto plannedIt = std::find_if(
                diagnostics.plannedQueueSyncs.begin(),
                diagnostics.plannedQueueSyncs.end(),
                [&](const PlannedQueueSyncDiagnostic& plannedSync)
                {
                    if (plannedSync.sourceQueue != actualSync.sourceQueue ||
                        plannedSync.targetQueue != actualSync.targetQueue ||
                        plannedSync.reason != actualSync.reason ||
                        plannedSync.targetPassIndex != actualSync.targetPassIndex ||
                        plannedSync.sourceBatchIndex >= diagnostics.plannedQueueBatches.size())
                    {
                        return false;
                    }

                    const PlannedQueueBatchDiagnostic& sourceBatch =
                        diagnostics.plannedQueueBatches[plannedSync.sourceBatchIndex];
                    return std::find(
                               sourceBatch.passIndices.begin(),
                               sourceBatch.passIndices.end(),
                               actualSync.sourcePassIndex) != sourceBatch.passIndices.end();
                });

            if (plannedIt != diagnostics.plannedQueueSyncs.end())
            {
                actualSync.coversPlannedSync = true;
                actualSync.plannedSyncIndex = plannedIt->syncIndex;
                plannedIt->coveredByActualSync = true;
                plannedIt->actualSyncIndex = actualSync.syncIndex;
                diagnostics.actualMatchedPlannedSyncCount++;
            }
            else
            {
                diagnostics.actualUnplannedQueueSyncCount++;
            }
        }
        for (const PlannedQueueSyncDiagnostic& plannedSync : diagnostics.plannedQueueSyncs)
        {
            if (plannedSync.coveredByActualSync)
            {
                diagnostics.plannedQueueSyncCoveredCount++;
            }
            else
            {
                diagnostics.plannedQueueSyncUncoveredCount++;
            }
        }

        diagnostics.resources.reserve(m_impl->textures.size() + m_impl->buffers.size());
        for (uint32 textureIndex = 0; textureIndex < m_impl->textures.size(); ++textureIndex)
        {
            const TextureResource& texture = m_impl->textures[textureIndex];
            ResourceDiagnostic resource;
            resource.type = DiagnosticResourceType::Texture;
            resource.index = textureIndex;
            resource.name = !texture.importedDiagnosticName.empty()
                ? texture.importedDiagnosticName
                : (texture.desc.debugName
                       ? texture.desc.debugName
                       : ("Texture" + std::to_string(textureIndex)));
            resource.imported = texture.imported;
            resource.importedResourceClass = texture.importedResourceClass;
            resource.pooled = texture.IsPooled();
            resource.used = texture.lifetime.isUsed;
            resource.firstUsePass = texture.lifetime.isUsed ? texture.lifetime.firstUsePass : RVX_INVALID_INDEX;
            resource.lastUsePass = texture.lifetime.isUsed ? texture.lifetime.lastUsePass : RVX_INVALID_INDEX;
            resource.estimatedMemoryBytes = texture.lifetime.memorySize != 0
                                                ? texture.lifetime.memorySize
                                                : EstimateRenderGraphTextureMemorySize(
                                                      texture.desc);
            resource.aliased = texture.alias.isAliased;
            resource.aliasHeapIndex = texture.alias.heapIndex;
            resource.aliasHeapOffset = texture.alias.heapOffset;
            resource.initialState = texture.initialState;
            resource.currentState = texture.currentState;
            resource.initialAccess = texture.initialAccessSnapshot.uniformAccess;
            resource.currentAccess = texture.currentAccessSnapshot.uniformAccess;
            resource.hasExportState = texture.exportState.has_value();
            resource.exportState = texture.exportState.value_or(RHIResourceState::Undefined);
            resource.hasExportAccess = texture.exportAccess.has_value();
            resource.exportAccess = texture.exportAccess.value_or(RHIAccessSnapshot{});
            resource.width = texture.desc.width;
            resource.height = texture.desc.height;
            resource.depth = texture.desc.depth;
            resource.mipLevels = texture.desc.mipLevels;
            resource.arraySize = texture.desc.arraySize;
            resource.format = texture.desc.format;

            if (resource.imported)
            {
                diagnostics.estimatedImportedMemoryBytes =
                    SaturatingAddRenderGraphEstimatedMemory(
                        diagnostics.estimatedImportedMemoryBytes,
                        resource.estimatedMemoryBytes);
                if (resource.used)
                {
                    diagnostics.estimatedUsedImportedMemoryBytes =
                        SaturatingAddRenderGraphEstimatedMemory(
                            diagnostics.estimatedUsedImportedMemoryBytes,
                            resource.estimatedMemoryBytes);
                }
            }
            else
            {
                diagnostics.estimatedTransientMemoryBytes =
                    SaturatingAddRenderGraphEstimatedMemory(
                        diagnostics.estimatedTransientMemoryBytes,
                        resource.estimatedMemoryBytes);
                if (resource.used)
                {
                    diagnostics.estimatedUsedTransientMemoryBytes =
                        SaturatingAddRenderGraphEstimatedMemory(
                            diagnostics.estimatedUsedTransientMemoryBytes,
                            resource.estimatedMemoryBytes);
                }
            }

            diagnostics.resources.push_back(std::move(resource));
        }

        for (uint32 bufferIndex = 0; bufferIndex < m_impl->buffers.size(); ++bufferIndex)
        {
            const BufferResource& buffer = m_impl->buffers[bufferIndex];
            ResourceDiagnostic resource;
            resource.type = DiagnosticResourceType::Buffer;
            resource.index = bufferIndex;
            resource.name = !buffer.importedDiagnosticName.empty()
                ? buffer.importedDiagnosticName
                : (buffer.desc.debugName
                       ? buffer.desc.debugName
                       : ("Buffer" + std::to_string(bufferIndex)));
            resource.imported = buffer.imported;
            resource.importedResourceClass = buffer.importedResourceClass;
            resource.pooled = buffer.IsPooled();
            resource.used = buffer.lifetime.isUsed;
            resource.firstUsePass = buffer.lifetime.isUsed ? buffer.lifetime.firstUsePass : RVX_INVALID_INDEX;
            resource.lastUsePass = buffer.lifetime.isUsed ? buffer.lifetime.lastUsePass : RVX_INVALID_INDEX;
            resource.estimatedMemoryBytes = buffer.lifetime.memorySize != 0
                                                ? buffer.lifetime.memorySize
                                                : EstimateRenderGraphBufferMemorySize(
                                                      buffer.desc);
            resource.aliased = buffer.alias.isAliased;
            resource.aliasHeapIndex = buffer.alias.heapIndex;
            resource.aliasHeapOffset = buffer.alias.heapOffset;
            resource.initialState = buffer.initialState;
            resource.currentState = buffer.currentState;
            resource.initialAccess = buffer.initialAccessSnapshot.uniformAccess;
            resource.currentAccess = buffer.currentAccessSnapshot.uniformAccess;
            resource.hasExportState = buffer.exportState.has_value();
            resource.exportState = buffer.exportState.value_or(RHIResourceState::Undefined);
            resource.hasExportAccess = buffer.exportAccess.has_value();
            resource.exportAccess = buffer.exportAccess.value_or(RHIAccessSnapshot{});
            resource.bufferSize = buffer.desc.size;
            resource.stride = buffer.desc.stride;

            if (resource.imported)
            {
                diagnostics.estimatedImportedMemoryBytes =
                    SaturatingAddRenderGraphEstimatedMemory(
                        diagnostics.estimatedImportedMemoryBytes,
                        resource.estimatedMemoryBytes);
                if (resource.used)
                {
                    diagnostics.estimatedUsedImportedMemoryBytes =
                        SaturatingAddRenderGraphEstimatedMemory(
                            diagnostics.estimatedUsedImportedMemoryBytes,
                            resource.estimatedMemoryBytes);
                }
            }
            else
            {
                diagnostics.estimatedTransientMemoryBytes =
                    SaturatingAddRenderGraphEstimatedMemory(
                        diagnostics.estimatedTransientMemoryBytes,
                        resource.estimatedMemoryBytes);
                if (resource.used)
                {
                    diagnostics.estimatedUsedTransientMemoryBytes =
                        SaturatingAddRenderGraphEstimatedMemory(
                            diagnostics.estimatedUsedTransientMemoryBytes,
                            resource.estimatedMemoryBytes);
                }
            }

            diagnostics.resources.push_back(std::move(resource));
        }

        return diagnostics;
    }

    std::string RenderGraph::ExportDiagnosticsText() const
    {
        return GetDiagnostics().ExportText();
    }

    std::string RenderGraph::Diagnostics::ExportText() const
    {
        const auto& diagnostics = *this;
        std::ostringstream ss;

        ss << "RenderGraph Diagnostics\n";
        ss << "Schema: " << diagnostics.schemaVersion << " (" << diagnostics.schemaId << ")\n";
        ss << "Passes: " << diagnostics.passes.size()
           << " total, " << diagnostics.compileStats.culledPasses << " culled\n";
        ss << "Resources: " << diagnostics.resources.size()
           << " total, " << diagnostics.compileStats.totalTransientTextures << " transient textures, "
           << diagnostics.compileStats.totalTransientBuffers << " transient buffers\n";
        ss << "Barriers: " << diagnostics.compileStats.barrierCount
           << " total (" << diagnostics.compileStats.textureBarrierCount << " texture, "
           << diagnostics.compileStats.bufferBarrierCount << " buffer)\n";
        ss << "Buffer range barriers: "
           << (diagnostics.compileStats.bufferRangeBarriersSupported
                   ? "supported"
                   : "whole-resource only")
           << ", collapsed usages="
           << diagnostics.compileStats.bufferRangeBarrierCollapseCount << "\n";
        ss << "Scoped access: mismatches="
           << diagnostics.compileStats.accessSnapshotMismatchCount
           << ", compatibility projections="
           << diagnostics.compileStats.compatibilityStateProjectionCount << "\n";
        ss << "Plan hash: " << diagnostics.compileStats.planHash << "\n";
        ss << "Queue contract: requested="
           << (diagnostics.compileStats.requestedQueuePolicy ==
                       RGQueuePolicy::PreferMultiQueue
                   ? "PreferMultiQueue"
                   : "GraphicsOnly")
           << ", final="
           << (diagnostics.compileStats.finalQueuePolicy ==
                       RGQueuePolicy::PreferMultiQueue
                   ? "MultiQueue"
                   : "GraphicsOnly")
           << ", fallbackReason="
           << (diagnostics.compileStats.queueFallbackReason.empty()
                   ? "None"
                   : diagnostics.compileStats.queueFallbackReason)
           << ", execution mismatches="
           << diagnostics.compileStats.executionQueueMismatchCount << "\n";
        ss << "Last execution: passes=" << diagnostics.compileStats.lastExecutedPassCount
           << ", cpuNs=" << diagnostics.compileStats.lastExecutionCpuDurationNanoseconds
           << ", parallelRecording="
           << (diagnostics.compileStats.parallelRecordingUsed ? "used" : "serial")
           << ", parallelLevels="
           << diagnostics.compileStats.lastParallelRecordingLevelCount
           << ", parallelBatches="
           << diagnostics.compileStats.lastParallelRecordingBatchCount << "\n";
        ss << "Execution ownership: realizations="
           << diagnostics.execution.physicalRealizationCount
           << ", partialRollbacks="
           << diagnostics.execution.partialRollbackCount
           << ", recordingLeases="
           << (diagnostics.execution.recordingTextureLeases +
               diagnostics.execution.recordingBufferLeases)
           << ", inFlightLeases="
           << (diagnostics.execution.inFlightTextureLeases +
               diagnostics.execution.inFlightBufferLeases) << "\n";
        ss << "Estimated transient memory: " << diagnostics.estimatedTransientMemoryBytes << " bytes\n";
        ss << "Estimated used transient memory: " << diagnostics.estimatedUsedTransientMemoryBytes << " bytes\n";
        ss << "Estimated imported memory: " << diagnostics.estimatedImportedMemoryBytes << " bytes\n";
        ss << "Estimated used imported memory: "
           << diagnostics.estimatedUsedImportedMemoryBytes << " bytes\n";
        ss << "Aliasing: " << (diagnostics.compileStats.memoryAliasingEnabled ? "enabled" : "disabled")
           << ", memory without aliasing " << diagnostics.compileStats.memoryWithoutAliasing
           << " bytes, memory with aliasing " << diagnostics.compileStats.memoryWithAliasing << " bytes\n";
        ss << "Async compute: supported=" << (diagnostics.compileStats.asyncComputeSupported ? "true" : "false")
           << ", fallback=" << (diagnostics.compileStats.asyncFallbackUsed ? "true" : "false")
           << ", reason=" << ToDiagnosticString(diagnostics.compileStats.asyncFallbackReason)
           << ", eligible=" << diagnostics.compileStats.asyncComputeEligiblePasses
           << ", scheduled=" << diagnostics.compileStats.asyncComputeScheduledPasses
           << ", graphicsScheduled=" << diagnostics.compileStats.asyncGraphicsScheduledPasses
           << ", fenceSignals=" << diagnostics.compileStats.asyncFenceSignalCount
           << ", fenceWaits=" << diagnostics.compileStats.asyncFenceWaitCount
           << ", crossQueueDeps=" << diagnostics.compileStats.asyncCrossQueueDependencyCount
           << ", finalJoins=" << diagnostics.compileStats.asyncFinalQueueJoinCount << "\n";
        ss << "Schedule efficiency: plannedBatches=" << diagnostics.plannedQueueBatchCount
           << ", plannedLevels=" << diagnostics.plannedDependencyLevelCount
           << ", plannedComputeBatches=" << diagnostics.plannedComputeBatchCount
           << ", plannedCopyBatches=" << diagnostics.plannedCopyBatchCount
           << ", terminalGraphicsBatch=";
        if (diagnostics.plannedTerminalGraphicsBatchIndex == RVX_INVALID_INDEX)
        {
            ss << "invalid";
        }
        else
        {
            ss << diagnostics.plannedTerminalGraphicsBatchIndex;
        }
        ss
           << ", plannedOverlapLevels=" << diagnostics.plannedAsyncOverlapCandidateLevelCount
           << ", plannedSyncs=" << diagnostics.plannedQueueSyncCount
           << ", plannedCrossQueueSyncs=" << diagnostics.plannedCrossQueueSyncCount
           << ", plannedCoveredSyncs=" << diagnostics.plannedQueueSyncCoveredCount
           << ", plannedUncoveredSyncs=" << diagnostics.plannedQueueSyncUncoveredCount
           << ", actualBatches=" << diagnostics.actualQueueBatchCount
           << ", actualSwitches=" << diagnostics.actualQueueSwitchCount
           << ", actualSyncs=" << diagnostics.actualQueueSyncCount
           << ", actualCrossQueueSyncs=" << diagnostics.actualCrossQueueSyncCount
           << ", actualMatchedPlannedSyncs=" << diagnostics.actualMatchedPlannedSyncCount
           << ", actualUnplannedSyncs=" << diagnostics.actualUnplannedQueueSyncCount
           << ", actualConservativeFinalJoins=" << diagnostics.actualConservativeFinalJoinCount << "\n";

        ss << "\nExecution Order:\n";
        for (uint32 passIndex : diagnostics.executionOrder)
        {
            ss << "  " << passIndex << "\n";
        }

        ss << "\nPlanned Queue Batches:\n";
        for (const PlannedQueueBatchDiagnostic& batch : diagnostics.plannedQueueBatches)
        {
            ss << "  [" << batch.batchIndex << "] level=" << batch.dependencyLevel
               << " queue=" << ToDiagnosticString(batch.queue)
               << " passes=" << FormatPassIndexList(batch.passIndices)
               << " prerequisites="
               << FormatPassIndexList(batch.prerequisiteBatchIndices)
               << " prerequisiteSyncs="
               << FormatPassIndexList(batch.prerequisiteSyncIndices)
               << " initialRelease="
               << (batch.syntheticInitialRelease ? "true" : "false")
               << " terminal="
               << (batch.syntheticTerminal ? "true" : "false") << "\n";
        }

        ss << "\nPlanned Queue Syncs:\n";
        for (const PlannedQueueSyncDiagnostic& sync : diagnostics.plannedQueueSyncs)
        {
            ss << "  [" << sync.syncIndex << "] batch" << sync.sourceBatchIndex
               << " " << ToDiagnosticString(sync.sourceQueue)
               << " -> batch" << sync.targetBatchIndex
               << " " << ToDiagnosticString(sync.targetQueue)
               << " reason=" << ToDiagnosticString(sync.reason)
               << " sourcePass=";
            if (sync.sourcePassIndex == RVX_INVALID_INDEX)
            {
                ss << "invalid";
            }
            else
            {
                ss << sync.sourcePassIndex;
            }
            ss << " targetPass=";
            if (sync.targetPassIndex == RVX_INVALID_INDEX)
            {
                ss << "invalid";
            }
            else
            {
                ss << sync.targetPassIndex;
            }
            ss << " covered=" << (sync.coveredByActualSync ? "true" : "false")
               << " actualSync=";
            if (sync.actualSyncIndex == RVX_INVALID_INDEX)
            {
                ss << "invalid";
            }
            else
            {
                ss << sync.actualSyncIndex;
            }
            ss << "\n";
        }

        ss << "\nQueue Batches:\n";
        for (const QueueBatchDiagnostic& batch : diagnostics.queueBatches)
        {
            ss << "  [" << batch.batchIndex << "] queue=" << ToDiagnosticString(batch.queue)
               << " serial=[" << batch.firstExecutionSerial << "," << batch.lastExecutionSerial << "]"
               << " passes=" << FormatPassIndexList(batch.passIndices)
               << " cpuNs=" << batch.cpuDurationNanoseconds << "\n";
        }

        ss << "\nQueue Syncs:\n";
        for (const QueueSyncDiagnostic& sync : diagnostics.queueSyncs)
        {
            ss << "  [" << sync.syncIndex << "] "
               << ToDiagnosticString(sync.sourceQueue) << " -> "
               << ToDiagnosticString(sync.targetQueue)
               << " reason=" << ToDiagnosticString(sync.reason)
               << " fence=" << sync.fenceValue
               << " sourcePass=";
            if (sync.sourcePassIndex == RVX_INVALID_INDEX)
            {
                ss << "invalid";
            }
            else
            {
                ss << sync.sourcePassIndex;
            }
            ss << " targetPass=";
            if (sync.targetPassIndex == RVX_INVALID_INDEX)
            {
                ss << "invalid";
            }
            else
            {
                ss << sync.targetPassIndex;
            }
            ss << " coversPlanned=" << (sync.coversPlannedSync ? "true" : "false")
               << " plannedSync=";
            if (sync.plannedSyncIndex == RVX_INVALID_INDEX)
            {
                ss << "invalid";
            }
            else
            {
                ss << sync.plannedSyncIndex;
            }
            ss << "\n";
        }

        ss << "\nPasses:\n";
        for (const PassDiagnostic& pass : diagnostics.passes)
        {
            ss << "  [" << pass.index << "] " << pass.name
               << " type=" << ToDiagnosticString(pass.type)
               << " culled=" << (pass.culled ? "true" : "false")
               << " executed=" << (pass.executedLastRun ? "true" : "false")
               << " semanticSuccess="
               << (pass.semanticExecutionSucceededLastRun ? "true" : "false")
               << " queue=" << ToDiagnosticString(pass.executionQueue)
               << " serial=";
            if (pass.executionSerial == RVX_INVALID_INDEX)
            {
                ss << "invalid";
            }
            else
            {
                ss << pass.executionSerial;
            }
            ss << " cpuNs=" << pass.cpuDurationNanoseconds
               << " plannedQueue="
               << ToDiagnosticString(pass.plannedExecutionQueue)
               << " dependencies=" << FormatPassIndexList(pass.dependencies)
               << " dependents=" << FormatPassIndexList(pass.dependents)
               << " usages=" << pass.usages.size()
               << " barriers=" << (pass.textureBarrierCount + pass.bufferBarrierCount)
               << "\n";

            for (const ResourceUsageDiagnostic& usage : pass.usages)
            {
                ss << "    " << ToDiagnosticString(usage.access)
                   << " " << ToDiagnosticString(usage.type)
                   << "[" << usage.resourceIndex << "]"
                   << " state=" << static_cast<uint32>(usage.desiredState)
                   << "\n";
            }
        }

        ss << "\nResources:\n";
        for (const ResourceDiagnostic& resource : diagnostics.resources)
        {
            ss << "  " << ToDiagnosticString(resource.type)
               << "[" << resource.index << "] " << resource.name
               << " imported=" << (resource.imported ? "true" : "false")
               << " importedClass="
               << ToDiagnosticString(resource.importedResourceClass)
               << " used=" << (resource.used ? "true" : "false")
               << " memory=" << resource.estimatedMemoryBytes;
            if (resource.used)
            {
                ss << " lifetime=[" << resource.firstUsePass << "," << resource.lastUsePass << "]";
            }
            if (resource.aliased)
            {
                ss << " aliasHeap=" << resource.aliasHeapIndex
                   << " offset=" << resource.aliasHeapOffset;
            }
            ss << "\n";
        }

        return ss.str();
    }

    std::string RenderGraph::ExportDiagnosticsJson() const
    {
        return GetDiagnostics().ExportJson();
    }

    std::string RenderGraph::Diagnostics::ExportJson() const
    {
        const auto& diagnostics = *this;
        const CompileStats& stats = diagnostics.compileStats;
        std::ostringstream ss;

        ss << "{\n";
        ss << "  \"schemaVersion\": " << diagnostics.schemaVersion << ",\n";
        ss << "  \"schemaId\": " << JsonString(diagnostics.schemaId) << ",\n";
        ss << "  \"id\": \"renderGraphDiagnosticsJson\",\n";
        ss << "  \"kind\": \"RenderGraphDiagnosticsJson\",\n";
        ss << "  \"contentType\": \"application/json\",\n";
        ss << "  \"contentHash\": \"\",\n";
        ss << "  \"relativePath\": \"\",\n";
        ss << "  \"compile\": {\n";
        ss << "    \"compileValid\": " << JsonBool(stats.compileValid) << ",\n";
        ss << "    \"planHash\": " << stats.planHash << ",\n";
        ss << "    \"executionOrderFallbackUsed\": " << JsonBool(stats.executionOrderFallbackUsed) << ",\n";
        ss << "    \"totalPasses\": " << stats.totalPasses << ",\n";
        ss << "    \"culledPasses\": " << stats.culledPasses << ",\n";
        ss << "    \"validationWarningCount\": " << stats.validationWarningCount << ",\n";
        ss << "    \"validationErrorCount\": " << stats.validationErrorCount << ",\n";
        ss << "    \"barrierCount\": " << stats.barrierCount << ",\n";
        ss << "    \"textureBarrierCount\": " << stats.textureBarrierCount << ",\n";
        ss << "    \"bufferBarrierCount\": " << stats.bufferBarrierCount << ",\n";
        ss << "    \"bufferRangeBarriersSupported\": "
           << JsonBool(stats.bufferRangeBarriersSupported) << ",\n";
        ss << "    \"bufferRangeBarrierCollapseCount\": "
           << stats.bufferRangeBarrierCollapseCount << ",\n";
        ss << "    \"accessSnapshotMismatchCount\": " << stats.accessSnapshotMismatchCount << ",\n";
        ss << "    \"compatibilityStateProjectionCount\": " << stats.compatibilityStateProjectionCount << ",\n";
        ss << "    \"asyncComputeSupported\": " << JsonBool(stats.asyncComputeSupported) << ",\n";
        ss << "    \"asyncFallbackUsed\": " << JsonBool(stats.asyncFallbackUsed) << ",\n";
        ss << "    \"asyncFallbackReason\": " << JsonString(ToDiagnosticString(stats.asyncFallbackReason)) << ",\n";
        ss << "    \"asyncComputeEligiblePasses\": " << stats.asyncComputeEligiblePasses << ",\n";
        ss << "    \"asyncComputeScheduledPasses\": " << stats.asyncComputeScheduledPasses << ",\n";
        ss << "    \"asyncGraphicsScheduledPasses\": " << stats.asyncGraphicsScheduledPasses << ",\n";
        ss << "    \"asyncFenceSignalCount\": " << stats.asyncFenceSignalCount << ",\n";
        ss << "    \"asyncFenceWaitCount\": " << stats.asyncFenceWaitCount << ",\n";
        ss << "    \"asyncCrossQueueDependencyCount\": " << stats.asyncCrossQueueDependencyCount << ",\n";
        ss << "    \"asyncFinalQueueJoinCount\": " << stats.asyncFinalQueueJoinCount << ",\n";
        ss << "    \"executionQueueMismatchCount\": "
           << stats.executionQueueMismatchCount << ",\n";
        ss << "    \"lastExecutedPassCount\": " << stats.lastExecutedPassCount << ",\n";
        ss << "    \"lastExecutionCpuDurationNanoseconds\": " << stats.lastExecutionCpuDurationNanoseconds << ",\n";
        ss << "    \"parallelRecordingEnabled\": "
           << JsonBool(stats.parallelRecordingEnabled) << ",\n";
        ss << "    \"parallelRecordingUsed\": "
           << JsonBool(stats.parallelRecordingUsed) << ",\n";
        ss << "    \"lastParallelRecordingLevelCount\": "
           << stats.lastParallelRecordingLevelCount << ",\n";
        ss << "    \"lastParallelRecordingBatchCount\": "
           << stats.lastParallelRecordingBatchCount << ",\n";
        ss << "    \"requestedQueuePolicy\": "
           << JsonString(stats.requestedQueuePolicy ==
                             RGQueuePolicy::PreferMultiQueue
                         ? "PreferMultiQueue"
                         : "GraphicsOnly") << ",\n";
        ss << "    \"finalQueuePolicy\": "
           << JsonString(stats.finalQueuePolicy ==
                             RGQueuePolicy::PreferMultiQueue
                         ? "MultiQueue"
                         : "GraphicsOnly") << ",\n";
        ss << "    \"queueFallbackReason\": "
           << JsonString(stats.queueFallbackReason) << "\n";
        ss << "  },\n";

        const ExecutionDiagnostics& execution = diagnostics.execution;
        ss << "  \"execution\": {\n";
        ss << "    \"physicalRealizationCount\": "
           << execution.physicalRealizationCount << ",\n";
        ss << "    \"partialRollbackCount\": "
           << execution.partialRollbackCount << ",\n";
        ss << "    \"recordingTextureLeases\": "
           << execution.recordingTextureLeases << ",\n";
        ss << "    \"recordingBufferLeases\": "
           << execution.recordingBufferLeases << ",\n";
        ss << "    \"inFlightTextureLeases\": "
           << execution.inFlightTextureLeases << ",\n";
        ss << "    \"inFlightBufferLeases\": "
           << execution.inFlightBufferLeases << ",\n";
        ss << "    \"leaseCommitCount\": "
           << execution.leaseCommitCount << ",\n";
        ss << "    \"leaseAbortCount\": "
           << execution.leaseAbortCount << ",\n";
        ss << "    \"leaseDeviceLostCount\": "
           << execution.leaseDeviceLostCount << ",\n";
        ss << "    \"leaseValidationFailureCount\": "
           << execution.leaseValidationFailureCount << ",\n";
        ss << "    \"transientViewCount\": "
           << execution.transientViewCount << ",\n";
        ss << "    \"transientViewCreationFailures\": "
           << execution.transientViewCreationFailures << ",\n";

        const auto writeDescriptorAllocator =
            [&ss](const char* name,
                  const RHIDescriptorAllocatorStats& descriptor,
                  bool trailingComma)
        {
            ss << "    \"" << name << "\": {"
               << "\"currentPages\": " << descriptor.currentPages << ", "
               << "\"peakPages\": " << descriptor.peakPages << ", "
               << "\"activeDescriptors\": "
               << descriptor.activeDescriptors << ", "
               << "\"peakActiveDescriptors\": "
               << descriptor.peakActiveDescriptors << ", "
               << "\"allocationFailures\": "
               << descriptor.allocationFailures << ", "
               << "\"validationFailures\": "
               << descriptor.validationFailures << "}"
               << (trailingComma ? ",\n" : "\n");
        };
        writeDescriptorAllocator(
            "resourceViewDescriptors",
            execution.descriptors.resourceViews,
            true);
        writeDescriptorAllocator(
            "samplerDescriptors",
            execution.descriptors.samplers,
            true);
        writeDescriptorAllocator(
            "renderTargetDescriptors",
            execution.descriptors.renderTargets,
            true);
        writeDescriptorAllocator(
            "depthStencilDescriptors",
            execution.descriptors.depthStencils,
            false);
        ss << "  },\n";

        ss << "  \"memory\": {\n";
        ss << "    \"memoryAliasingEnabled\": " << JsonBool(stats.memoryAliasingEnabled) << ",\n";
        ss << "    \"memoryAliasingUnsupportedRequested\": "
           << JsonBool(stats.memoryAliasingUnsupportedRequested) << ",\n";
        ss << "    \"explicitAliasingBarriersSupported\": "
           << JsonBool(stats.explicitAliasingBarriersSupported) << ",\n";
        ss << "    \"totalTransientTextures\": " << stats.totalTransientTextures << ",\n";
        ss << "    \"totalTransientBuffers\": " << stats.totalTransientBuffers << ",\n";
        ss << "    \"aliasedTextureCount\": " << stats.aliasedTextureCount << ",\n";
        ss << "    \"aliasedBufferCount\": " << stats.aliasedBufferCount << ",\n";
        ss << "    \"transientHeapCount\": " << stats.transientHeapCount << ",\n";
        ss << "    \"memoryWithoutAliasing\": " << stats.memoryWithoutAliasing << ",\n";
        ss << "    \"memoryWithAliasing\": " << stats.memoryWithAliasing << ",\n";
        ss << "    \"estimatedTransientMemoryBytes\": " << diagnostics.estimatedTransientMemoryBytes << ",\n";
        ss << "    \"estimatedUsedTransientMemoryBytes\": " << diagnostics.estimatedUsedTransientMemoryBytes << ",\n";
        ss << "    \"estimatedImportedMemoryBytes\": " << diagnostics.estimatedImportedMemoryBytes << ",\n";
        ss << "    \"estimatedUsedImportedMemoryBytes\": "
           << diagnostics.estimatedUsedImportedMemoryBytes << "\n";
        ss << "  },\n";

        ss << "  \"schedule\": {\n";
        ss << "    \"plannedQueueBatchCount\": " << diagnostics.plannedQueueBatchCount << ",\n";
        ss << "    \"plannedDependencyLevelCount\": " << diagnostics.plannedDependencyLevelCount << ",\n";
        ss << "    \"plannedAsyncOverlapCandidateLevelCount\": "
           << diagnostics.plannedAsyncOverlapCandidateLevelCount << ",\n";
        ss << "    \"plannedComputeBatchCount\": " << diagnostics.plannedComputeBatchCount << ",\n";
        ss << "    \"plannedCopyBatchCount\": " << diagnostics.plannedCopyBatchCount << ",\n";
        ss << "    \"plannedTerminalGraphicsBatchIndex\": ";
        WriteOptionalIndex(ss, diagnostics.plannedTerminalGraphicsBatchIndex);
        ss << ",\n";
        ss << "    \"plannedQueueSyncCount\": " << diagnostics.plannedQueueSyncCount << ",\n";
        ss << "    \"plannedCrossQueueSyncCount\": " << diagnostics.plannedCrossQueueSyncCount << ",\n";
        ss << "    \"plannedQueueSyncCoveredCount\": " << diagnostics.plannedQueueSyncCoveredCount << ",\n";
        ss << "    \"plannedQueueSyncUncoveredCount\": " << diagnostics.plannedQueueSyncUncoveredCount << ",\n";
        ss << "    \"actualQueueBatchCount\": " << diagnostics.actualQueueBatchCount << ",\n";
        ss << "    \"actualQueueSwitchCount\": " << diagnostics.actualQueueSwitchCount << ",\n";
        ss << "    \"actualQueueSyncCount\": " << diagnostics.actualQueueSyncCount << ",\n";
        ss << "    \"actualCrossQueueSyncCount\": " << diagnostics.actualCrossQueueSyncCount << ",\n";
        ss << "    \"actualMatchedPlannedSyncCount\": "
           << diagnostics.actualMatchedPlannedSyncCount << ",\n";
        ss << "    \"actualUnplannedQueueSyncCount\": "
           << diagnostics.actualUnplannedQueueSyncCount << ",\n";
        ss << "    \"actualConservativeFinalJoinCount\": "
           << diagnostics.actualConservativeFinalJoinCount << "\n";
        ss << "  },\n";

        ss << "  \"executionOrder\": ";
        WriteIndexArray(ss, diagnostics.executionOrder);
        ss << ",\n";

        ss << "  \"passes\": [\n";
        for (size_t i = 0; i < diagnostics.passes.size(); ++i)
        {
            const PassDiagnostic& pass = diagnostics.passes[i];
            ss << "    {\n";
            ss << "      \"index\": " << pass.index << ",\n";
            ss << "      \"name\": " << JsonString(pass.name) << ",\n";
            ss << "      \"type\": " << JsonString(ToDiagnosticString(pass.type)) << ",\n";
            ss << "      \"culled\": " << JsonBool(pass.culled) << ",\n";
            ss << "      \"plannedExecutionQueue\": "
               << JsonString(ToDiagnosticString(pass.plannedExecutionQueue)) << ",\n";
            ss << "      \"executedLastRun\": " << JsonBool(pass.executedLastRun) << ",\n";
            ss << "      \"semanticExecutionSucceededLastRun\": "
               << JsonBool(pass.semanticExecutionSucceededLastRun) << ",\n";
            ss << "      \"semanticExecutionDiagnostic\": "
               << JsonString(pass.semanticExecutionDiagnostic) << ",\n";
            ss << "      \"executionQueue\": " << JsonString(ToDiagnosticString(pass.executionQueue)) << ",\n";
            ss << "      \"executionSerial\": ";
            WriteOptionalIndex(ss, pass.executionSerial);
            ss << ",\n";
            ss << "      \"cpuDurationNanoseconds\": " << pass.cpuDurationNanoseconds << ",\n";
            ss << "      \"textureBarrierCount\": " << pass.textureBarrierCount << ",\n";
            ss << "      \"bufferBarrierCount\": " << pass.bufferBarrierCount << ",\n";
            ss << "      \"aliasingBarrierCount\": " << pass.aliasingBarrierCount << ",\n";
            ss << "      \"dependencies\": ";
            WriteIndexArray(ss, pass.dependencies);
            ss << ",\n";
            ss << "      \"dependents\": ";
            WriteIndexArray(ss, pass.dependents);
            ss << ",\n";
            ss << "      \"usages\": [\n";
            for (size_t usageIndex = 0; usageIndex < pass.usages.size(); ++usageIndex)
            {
                const ResourceUsageDiagnostic& usage = pass.usages[usageIndex];
                ss << "        {\n";
                ss << "          \"type\": " << JsonString(ToDiagnosticString(usage.type)) << ",\n";
                ss << "          \"access\": " << JsonString(ToDiagnosticString(usage.access)) << ",\n";
                ss << "          \"resourceIndex\": ";
                WriteOptionalIndex(ss, usage.resourceIndex);
                ss << ",\n";
                ss << "          \"desiredState\": " << static_cast<uint32>(usage.desiredState) << ",\n";
                ss << "          \"desiredAccess\": "
                   << JsonString(DescribeRHIAccessSnapshot(usage.desiredAccess)) << ",\n";
                ss << "          \"shaderStages\": " << static_cast<uint32>(usage.stages) << ",\n";
                ss << "          \"hasSubresourceRange\": " << JsonBool(usage.hasSubresourceRange) << ",\n";
                ss << "          \"hasRange\": " << JsonBool(usage.hasRange) << ",\n";
                ss << "          \"offset\": " << usage.offset << ",\n";
                ss << "          \"size\": " << usage.size << "\n";
                ss << "        }" << (usageIndex + 1 < pass.usages.size() ? "," : "") << "\n";
            }
            ss << "      ]\n";
            ss << "    }" << (i + 1 < diagnostics.passes.size() ? "," : "") << "\n";
        }
        ss << "  ],\n";

        ss << "  \"resources\": [\n";
        for (size_t i = 0; i < diagnostics.resources.size(); ++i)
        {
            const ResourceDiagnostic& resource = diagnostics.resources[i];
            ss << "    {\n";
            ss << "      \"type\": " << JsonString(ToDiagnosticString(resource.type)) << ",\n";
            ss << "      \"index\": " << resource.index << ",\n";
            ss << "      \"name\": " << JsonString(resource.name) << ",\n";
            ss << "      \"imported\": " << JsonBool(resource.imported) << ",\n";
            ss << "      \"importedResourceClass\": "
               << JsonString(ToDiagnosticString(resource.importedResourceClass))
               << ",\n";
            ss << "      \"pooled\": " << JsonBool(resource.pooled) << ",\n";
            ss << "      \"used\": " << JsonBool(resource.used) << ",\n";
            ss << "      \"firstUsePass\": ";
            WriteOptionalIndex(ss, resource.firstUsePass);
            ss << ",\n";
            ss << "      \"lastUsePass\": ";
            WriteOptionalIndex(ss, resource.lastUsePass);
            ss << ",\n";
            ss << "      \"estimatedMemoryBytes\": " << resource.estimatedMemoryBytes << ",\n";
            ss << "      \"aliased\": " << JsonBool(resource.aliased) << ",\n";
            ss << "      \"aliasHeapIndex\": ";
            WriteOptionalIndex(ss, resource.aliasHeapIndex);
            ss << ",\n";
            ss << "      \"aliasHeapOffset\": " << resource.aliasHeapOffset << ",\n";
            ss << "      \"initialState\": " << static_cast<uint32>(resource.initialState) << ",\n";
            ss << "      \"currentState\": " << static_cast<uint32>(resource.currentState) << ",\n";
            ss << "      \"initialAccess\": " << JsonString(DescribeRHIAccessSnapshot(resource.initialAccess)) << ",\n";
            ss << "      \"currentAccess\": " << JsonString(DescribeRHIAccessSnapshot(resource.currentAccess)) << ",\n";
            ss << "      \"hasExportState\": " << JsonBool(resource.hasExportState) << ",\n";
            ss << "      \"exportState\": " << static_cast<uint32>(resource.exportState) << ",\n";
            ss << "      \"hasExportAccess\": " << JsonBool(resource.hasExportAccess) << ",\n";
            ss << "      \"exportAccess\": " << JsonString(DescribeRHIAccessSnapshot(resource.exportAccess)) << ",\n";
            ss << "      \"width\": " << resource.width << ",\n";
            ss << "      \"height\": " << resource.height << ",\n";
            ss << "      \"depth\": " << resource.depth << ",\n";
            ss << "      \"mipLevels\": " << resource.mipLevels << ",\n";
            ss << "      \"arraySize\": " << resource.arraySize << ",\n";
            ss << "      \"format\": " << static_cast<uint32>(resource.format) << ",\n";
            ss << "      \"bufferSize\": " << resource.bufferSize << ",\n";
            ss << "      \"stride\": " << resource.stride << "\n";
            ss << "    }" << (i + 1 < diagnostics.resources.size() ? "," : "") << "\n";
        }
        ss << "  ],\n";

        ss << "  \"plannedQueueBatches\": [\n";
        for (size_t i = 0; i < diagnostics.plannedQueueBatches.size(); ++i)
        {
            const PlannedQueueBatchDiagnostic& batch = diagnostics.plannedQueueBatches[i];
            ss << "    {\n";
            ss << "      \"batchIndex\": " << batch.batchIndex << ",\n";
            ss << "      \"dependencyLevel\": " << batch.dependencyLevel << ",\n";
            ss << "      \"queue\": " << JsonString(ToDiagnosticString(batch.queue)) << ",\n";
            ss << "      \"passIndices\": ";
            WriteIndexArray(ss, batch.passIndices);
            ss << ",\n";
            ss << "      \"prerequisiteBatchIndices\": ";
            WriteIndexArray(ss, batch.prerequisiteBatchIndices);
            ss << ",\n";
            ss << "      \"prerequisiteSyncIndices\": ";
            WriteIndexArray(ss, batch.prerequisiteSyncIndices);
            ss << ",\n";
            ss << "      \"syntheticInitialRelease\": "
               << JsonBool(batch.syntheticInitialRelease) << ",\n";
            ss << "      \"syntheticTerminal\": "
               << JsonBool(batch.syntheticTerminal) << "\n";
            ss << "    }" << (i + 1 < diagnostics.plannedQueueBatches.size() ? "," : "") << "\n";
        }
        ss << "  ],\n";

        ss << "  \"plannedQueueSyncs\": [\n";
        for (size_t i = 0; i < diagnostics.plannedQueueSyncs.size(); ++i)
        {
            const PlannedQueueSyncDiagnostic& sync = diagnostics.plannedQueueSyncs[i];
            ss << "    {\n";
            ss << "      \"syncIndex\": " << sync.syncIndex << ",\n";
            ss << "      \"sourceBatchIndex\": ";
            WriteOptionalIndex(ss, sync.sourceBatchIndex);
            ss << ",\n";
            ss << "      \"targetBatchIndex\": ";
            WriteOptionalIndex(ss, sync.targetBatchIndex);
            ss << ",\n";
            ss << "      \"sourceQueue\": " << JsonString(ToDiagnosticString(sync.sourceQueue)) << ",\n";
            ss << "      \"targetQueue\": " << JsonString(ToDiagnosticString(sync.targetQueue)) << ",\n";
            ss << "      \"reason\": " << JsonString(ToDiagnosticString(sync.reason)) << ",\n";
            ss << "      \"sourcePassIndex\": ";
            WriteOptionalIndex(ss, sync.sourcePassIndex);
            ss << ",\n";
            ss << "      \"targetPassIndex\": ";
            WriteOptionalIndex(ss, sync.targetPassIndex);
            ss << ",\n";
            ss << "      \"coveredByActualSync\": " << JsonBool(sync.coveredByActualSync) << ",\n";
            ss << "      \"actualSyncIndex\": ";
            WriteOptionalIndex(ss, sync.actualSyncIndex);
            ss << "\n";
            ss << "    }" << (i + 1 < diagnostics.plannedQueueSyncs.size() ? "," : "") << "\n";
        }
        ss << "  ],\n";

        ss << "  \"queueBatches\": [\n";
        for (size_t i = 0; i < diagnostics.queueBatches.size(); ++i)
        {
            const QueueBatchDiagnostic& batch = diagnostics.queueBatches[i];
            ss << "    {\n";
            ss << "      \"batchIndex\": " << batch.batchIndex << ",\n";
            ss << "      \"queue\": " << JsonString(ToDiagnosticString(batch.queue)) << ",\n";
            ss << "      \"firstExecutionSerial\": ";
            WriteOptionalIndex(ss, batch.firstExecutionSerial);
            ss << ",\n";
            ss << "      \"lastExecutionSerial\": ";
            WriteOptionalIndex(ss, batch.lastExecutionSerial);
            ss << ",\n";
            ss << "      \"cpuDurationNanoseconds\": " << batch.cpuDurationNanoseconds << ",\n";
            ss << "      \"passIndices\": ";
            WriteIndexArray(ss, batch.passIndices);
            ss << "\n";
            ss << "    }" << (i + 1 < diagnostics.queueBatches.size() ? "," : "") << "\n";
        }
        ss << "  ],\n";

        ss << "  \"queueSyncs\": [\n";
        for (size_t i = 0; i < diagnostics.queueSyncs.size(); ++i)
        {
            const QueueSyncDiagnostic& sync = diagnostics.queueSyncs[i];
            ss << "    {\n";
            ss << "      \"syncIndex\": " << sync.syncIndex << ",\n";
            ss << "      \"sourceQueue\": " << JsonString(ToDiagnosticString(sync.sourceQueue)) << ",\n";
            ss << "      \"targetQueue\": " << JsonString(ToDiagnosticString(sync.targetQueue)) << ",\n";
            ss << "      \"reason\": " << JsonString(ToDiagnosticString(sync.reason)) << ",\n";
            ss << "      \"fenceValue\": " << sync.fenceValue << ",\n";
            ss << "      \"sourcePassIndex\": ";
            WriteOptionalIndex(ss, sync.sourcePassIndex);
            ss << ",\n";
            ss << "      \"targetPassIndex\": ";
            WriteOptionalIndex(ss, sync.targetPassIndex);
            ss << ",\n";
            ss << "      \"coversPlannedSync\": " << JsonBool(sync.coversPlannedSync) << ",\n";
            ss << "      \"plannedSyncIndex\": ";
            WriteOptionalIndex(ss, sync.plannedSyncIndex);
            ss << "\n";
            ss << "    }" << (i + 1 < diagnostics.queueSyncs.size() ? "," : "") << "\n";
        }
        ss << "  ]\n";
        ss << "}\n";

        return ss.str();
    }

    bool RenderGraph::SaveDiagnosticsJson(const char* filename) const
    {
        if (!filename || filename[0] == '\0')
        {
            return false;
        }

        std::ofstream file(filename, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        file << ExportDiagnosticsJson();
        return file.good();
    }

    void RenderGraph::SetMemoryAliasingEnabledForValidation(bool enabled)
    {
        if (!CanMutateDefinition(*m_impl, "memory aliasing policy change"))
            return;
        m_impl->memoryAliasingRequested = enabled;
        m_impl->enableMemoryAliasing =
            enabled && m_impl->device &&
            m_impl->device->GetCapabilities().supportsExplicitAliasingBarriers;
        if (enabled && m_impl->device && !m_impl->enableMemoryAliasing)
        {
            RVX_CORE_WARN("RenderGraph memory aliasing requested, but explicit aliasing barriers are unsupported; keeping aliasing disabled");
        }
    }

    bool RenderGraph::IsMemoryAliasingEnabled() const
    {
        return m_impl->enableMemoryAliasing;
    }

    void RenderGraph::ResetDefinitionForValidation()
    {
        m_impl->executionObservers.clear();
        // Views/descriptors must release before the physical textures they
        // reference when an unsubmitted graph is discarded.
        m_impl->textureViews.clear();
        m_impl->executionResources.clear();
        m_impl->ForgetConstantPage();
        for (auto& texture : m_impl->textures)
        {
            if (texture.pooledLease)
                static_cast<void>(texture.pooledLease->AbortUnsubmitted());
            texture.pooledLease.reset();
            texture.strongBinding.Reset();
            texture.borrowedValidationBinding = nullptr;
            texture.binding = RGPhysicalBinding::Unrealized;
        }
        for (auto& buffer : m_impl->buffers)
        {
            if (buffer.pooledLease)
                static_cast<void>(buffer.pooledLease->AbortUnsubmitted());
            buffer.pooledLease.reset();
            buffer.strongBinding.Reset();
            buffer.borrowedValidationBinding = nullptr;
            buffer.binding = RGPhysicalBinding::Unrealized;
        }

        m_impl->passes.clear();
        m_impl->textures.clear();
        m_impl->buffers.clear();
        m_impl->importedResourceOwners.clear();
        m_impl->textureDescSnapshots.clear();
        m_impl->bufferDescSnapshots.clear();
        m_impl->executionOrder.clear();
        m_impl->passDependencies.clear();
        m_impl->passDependents.clear();
        m_impl->initialQueueReleaseBatches.clear();
        m_impl->lastQueueSyncs.clear();
        m_impl->compileDiagnostics.clear();
        m_impl->transientHeaps.clear();
        m_impl->stats = {};
        m_impl->totalMemoryWithoutAliasing = 0;
        m_impl->totalMemoryWithAliasing = 0;
        m_impl->aliasedTextureCount = 0;
        m_impl->aliasedBufferCount = 0;
        m_impl->compatibilityStateProjectionCount = 0;
        m_impl->runtimeState = RenderGraphRuntimeState::Recording;
        m_impl->memoryAliasingRequested = false;
        m_impl->enableMemoryAliasing = false;
        m_impl->canonicalizeTransientPoolAccess = false;
        m_impl->recordingGeneration =
            AdvanceRecordingGeneration(m_impl->recordingGeneration);
    }

    std::string RenderGraph::ExportGraphviz() const
    {
        return GetDiagnostics().ExportGraphviz();
    }

    std::string RenderGraph::Diagnostics::ExportGraphviz() const
    {
        std::ostringstream ss;
        ss << "digraph RenderGraph {\n";
        ss << "  rankdir=LR;\n";
        ss << "  node [fontname=\"Helvetica\", fontsize=10];\n";
        ss << "  edge [color=\"#666666\"];\n\n";

        const auto appendLabel = [&ss](const std::string& name)
        {
            for (char c : name)
            {
                switch (c)
                {
                    case '"': ss << "\\\""; break;
                    case '\\': ss << "\\\\"; break;
                    case '\r': ss << "\\r"; break;
                    case '\n': ss << "\\n"; break;
                    default: ss << c; break;
                }
            }
        };

        // Subgraph for resources
        ss << "  subgraph cluster_resources {\n";
        ss << "    label=\"Resources\";\n";
        ss << "    style=dashed;\n";
        ss << "    color=\"#cccccc\";\n\n";

        for (const auto& resource : resources)
        {
            const bool texture = resource.type == DiagnosticResourceType::Texture;
            const char* fillColor = resource.imported ? "#b3d9ff"
                : (resource.aliased ? "#ffffb3" : "#b3ffb3");
            ss << (texture ? "    tex" : "    buf") << resource.index
               << (texture ? " [shape=ellipse, style=filled, fillcolor=\""
                           : " [shape=box, style=\"filled,rounded\", fillcolor=\"")
               << fillColor << "\", label=\"";
            appendLabel(resource.name);
            ss << "\\n";
            if (texture)
                ss << resource.width << "x" << resource.height;
            else
                ss << resource.bufferSize / 1024 << " KB";
            if (resource.aliased)
                ss << "\\n(aliased H" << resource.aliasHeapIndex << ")";
            ss << "\"];\n";
        }
        ss << "  }\n\n";

        // Pass nodes (boxes)
        ss << "  // Passes\n";
        for (size_t i = 0; i < passes.size(); ++i)
        {
            const auto& pass = passes[i];

            std::string color;
            if (pass.culled)
                color = "#e0e0e0";
            else if (pass.type == RenderGraphPassType::Compute)
                color = "#fff2cc";
            else if (pass.type == RenderGraphPassType::RayTracing)
                color = "#d9d2e9";
            else if (pass.type == RenderGraphPassType::Copy)
                color = "#d9ead3";
            else
                color = "#f4cccc";

            std::string style = pass.culled ? "dashed" : "filled";

            ss << "  pass" << i << " [shape=box, style=\"" << style << "\", fillcolor=\"" << color << "\", ";
            ss << "label=\"";
            appendLabel(pass.name);
            if (pass.culled)
                ss << "\\n(CULLED)";
            ss << "\"];\n";
        }

        // A texture may appear once per subresource. The DOT graph has
        // one edge of each applicable direction per pass and resource.
        const size_t textureCount = static_cast<size_t>(std::count_if(
            resources.begin(), resources.end(), [](const ResourceDiagnostic& resource)
            {
                return resource.type == DiagnosticResourceType::Texture;
            }));
        const size_t bufferCount = resources.size() - textureCount;
        std::vector<uint32> emitted;
        for (bool write : {false, true})
        {
            ss << (write ? "\n  // Write edges (pass -> resource)\n"
                         : "\n  // Read edges (resource -> pass)\n");
            for (auto type : {DiagnosticResourceType::Texture, DiagnosticResourceType::Buffer})
            {
                const bool texture = type == DiagnosticResourceType::Texture;
                emitted.assign(texture ? textureCount : bufferCount, RVX_INVALID_INDEX);
                const char* prefix = texture ? "tex" : "buf";
                for (const PassDiagnostic& pass : passes)
                {
                    for (const auto& usage : pass.usages)
                    {
                        if (usage.type != type ||
                            usage.access == (write ? DiagnosticAccessType::Read
                                                   : DiagnosticAccessType::Write))
                            continue;
                        const uint32 index = usage.resourceIndex;
                        if (index >= emitted.size() || emitted[index] == pass.index)
                            continue;
                        emitted[index] = pass.index;
                        if (write)
                            ss << "  pass" << pass.index << " -> " << prefix << index
                               << " [color=\"#cc3333\", style=bold];\n";
                        else
                            ss << "  " << prefix << index << " -> pass" << pass.index
                               << " [color=\"#3366cc\"];\n";
                    }
                }
            }
        }

        // Execution order edges
        if (executionOrder.size() > 1)
        {
            ss << "\n  // Execution order (invisible edges for layout)\n";
            ss << "  edge [style=invis];\n";
            for (size_t i = 1; i < executionOrder.size(); ++i)
            {
                ss << "  pass" << executionOrder[i - 1] << " -> pass" << executionOrder[i] << ";\n";
            }
        }

        // Legend
        ss << "\n  // Legend\n";
        ss << "  subgraph cluster_legend {\n";
        ss << "    label=\"Legend\";\n";
        ss << "    style=solid;\n";
        ss << "    rank=sink;\n";
        ss << "    legend_imported [shape=ellipse, style=filled, fillcolor=\"#b3d9ff\", label=\"Imported\"];\n";
        ss << "    legend_transient [shape=ellipse, style=filled, fillcolor=\"#b3ffb3\", label=\"Transient\"];\n";
        ss << "    legend_aliased [shape=ellipse, style=filled, fillcolor=\"#ffffb3\", label=\"Aliased\"];\n";
        ss << "    legend_graphics [shape=box, style=filled, fillcolor=\"#f4cccc\", label=\"Graphics\"];\n";
        ss << "    legend_compute [shape=box, style=filled, fillcolor=\"#fff2cc\", label=\"Compute\"];\n";
        ss << "    legend_raytracing [shape=box, style=filled, fillcolor=\"#d9d2e9\", label=\"RayTracing\"];\n";
        ss << "    legend_copy [shape=box, style=filled, fillcolor=\"#d9ead3\", label=\"Copy\"];\n";
        ss << "    legend_imported -> legend_transient -> legend_aliased -> legend_graphics -> legend_compute -> legend_raytracing -> legend_copy [style=invis];\n";
        ss << "  }\n";

        ss << "}\n";

        return ss.str();
    }

    bool RenderGraph::SaveGraphviz(const char* filename) const
    {
        std::string dot = ExportGraphviz();

        std::ofstream file(filename);
        if (!file.is_open())
        {
            return false;
        }

        file << dot;
        return file.good();
    }

} // namespace RVX
