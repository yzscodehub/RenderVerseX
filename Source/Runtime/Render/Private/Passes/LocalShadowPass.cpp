/**
 * @file LocalShadowPass.cpp
 * @brief RenderGraph-owned local point/spot shadow atlas recording.
 */

#include "Render/Passes/LocalShadowPass.h"

#include "Lighting/StaticLocalShadowCache.h"

#include <atomic>
#include <limits>
#include <mutex>
#include <utility>

namespace RVX
{
    struct LocalShadowPass::ExecutionState
    {
        uint32 expectedPageCount = 0;
        uint32 plannedPhysicalLayers = 0;
        uint64 retainedInstanceId = 0;
        uint64 reuseSourceFrame = 0;
        std::atomic<uint32> realizedPhysicalLayers{0};
        std::atomic<uint64> atlasResourceInstanceId{0};
        std::atomic<uint32> realizedPageCount{0};
        std::atomic<uint32> recordedPageCount{0};
        std::atomic<uint32> casterDrawCount{0};
        std::atomic<bool> failed{false};
        mutable std::mutex diagnosticMutex{};
        std::string diagnostic{};

        void Fail(std::string failure)
        {
            failed.store(true, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(diagnosticMutex);
            if (diagnostic.empty())
            {
                diagnostic = std::move(failure);
            }
        }

        [[nodiscard]] std::string GetDiagnostic() const
        {
            std::lock_guard<std::mutex> lock(diagnosticMutex);
            return diagnostic;
        }
    };

namespace
{
    struct LocalShadowPagePassData
    {
        RGTextureHandle atlas{};
        RGTextureViewHandle depthView{};
        LocalShadowAtlasPage page{};
        uint32 pageResolution = 0;
        LocalShadowCasterRecorder recordCasters{};
        std::shared_ptr<LocalShadowPass::ExecutionState> executionState{};
    };

    [[nodiscard]] bool IsRequestCompatible(
        const LocalShadowPassRequest& request,
        const LocalShadowAtlasPlan& plan) noexcept
    {
        return request.expectedAtlasPlanIdentity == 0 ||
               request.expectedAtlasPlanIdentity == plan.GetIdentityHash();
    }

    [[nodiscard]] bool IsGenerationCompatible(
        const LocalShadowPassRequest& request,
        const LocalShadowAtlasPlan& plan) noexcept
    {
        return request.expectedAtlasGeneration == 0 ||
               request.expectedAtlasGeneration == plan.GetAtlasGeneration();
    }

    [[nodiscard]] bool ValidateRetainedAtlas(
        RenderGraph& graph, const LocalShadowAtlasPlan& plan, const RHITextureDesc& expected,
        const StaticLocalShadowBinding& binding, RHIResourceInstanceId& actualId)
    {
        const auto texture = binding.atlas;
        if (!texture.IsValid() || texture.hasSubresourceRange ||
            texture.graphIdentity != graph.GetGraphIdentity() ||
            texture.recordingGeneration != graph.GetRecordingGeneration() ||
            binding.frameSequence != plan.GetFrameIdentity().frameSequence ||
            binding.atlasPlanIdentity != plan.GetIdentityHash() ||
            binding.atlasGeneration != plan.GetAtlasGeneration() ||
            binding.layers != expected.arraySize ||
            binding.reservedBytes < plan.GetTextureContract().estimatedAllocationBytes ||
            (binding.reused ? !binding.sourceFrame || binding.sourceFrame >= binding.frameSequence
                            : binding.sourceFrame != 0))
            return false;

        actualId = graph.GetImportedTextureInstanceId(texture);
        const auto* desc = graph.GetTextureDesc(texture);
        // Imported descriptors reflect the RHI resource, not its creation
        // label or optimized-clear hint. Only compare the physical fields.
        if (!actualId.IsValid() || actualId.value != binding.instanceId || !desc ||
            desc->width != expected.width || desc->height != expected.height ||
            desc->depth != expected.depth || desc->arraySize != expected.arraySize ||
            desc->sampleCount != expected.sampleCount || desc->mipLevels != expected.mipLevels ||
            desc->format != expected.format || desc->dimension != expected.dimension ||
            desc->usage != expected.usage)
            return false;

        // The owner normalizes a fully validated, presented image to one
        // shader-readable access on import. A miss imports a fresh allocation.
        const auto access = binding.reused
            ? MakeRHITextureAccessSnapshot(RHIResourceState::ShaderResource, RHIShaderStage::All,
                                           GPUQueueDomain::Graphics, RHIContentValidity::Valid)
            : MakeRHITextureAccessSnapshot(RHIResourceState::Undefined, RHIShaderStage::None,
                                           GPUQueueDomain::Graphics, RHIContentValidity::Invalid);
        return graph.GetRealizedAccess(texture) == access;
    }

    void AddPageDepthView(
        RenderGraphBuilder& builder,
        LocalShadowPagePassData& data)
    {
        const RHITextureDesc* const descriptor = builder.GetTextureDesc(data.atlas);
        if (descriptor == nullptr || descriptor->arraySize != data.executionState->plannedPhysicalLayers ||
            data.page.pageIndex >= descriptor->arraySize ||
            data.pageResolution == 0 || descriptor->width != data.pageResolution ||
            descriptor->height != data.pageResolution ||
            descriptor->format != RHIFormat::D32_FLOAT ||
            !HasFlag(descriptor->usage, RHITextureUsage::DepthStencil) ||
            !HasFlag(descriptor->usage, RHITextureUsage::ShaderResource))
        {
            data.executionState->Fail(
                "Local shadow atlas descriptor no longer matches the sealed CPU plan");
            return;
        }

        RHITextureViewDesc viewDesc;
        viewDesc.format = RHIFormat::D32_FLOAT;
        viewDesc.dimension = RHITextureDimension::Texture2D;
        viewDesc.subresourceRange = RHISubresourceRange{
            0, 1, data.page.pageIndex, 1, RHITextureAspect::Depth};
        viewDesc.type = RHITextureViewType::DepthStencil;
        viewDesc.debugName = "LocalShadowAtlasPageDSV";
        data.depthView = builder.Write(
            builder.CreateTextureView(data.atlas, viewDesc),
            MakeRGAccessDesc(RHIResourceState::DepthWrite,
                             RHIShaderStage::None,
                             RHIDiscardIntent::Discard));
        if (!data.depthView.IsValid())
        {
            data.executionState->Fail(
                "Local shadow atlas page depth view could not be declared");
            return;
        }
        // The retained owner declares the final access for its imported atlas.
        if (!data.executionState->retainedInstanceId)
            builder.SetExportState(data.atlas, RHIResourceState::ShaderResource);
    }
} // namespace

LocalShadowPass::~LocalShadowPass() = default;

LocalShadowPassOutput LocalShadowPass::AddToGraph(
    RenderGraph& graph,
    const LocalShadowPassRequest& request)
{
    m_pendingExecutionState.reset();
    m_lastExecutionEvidence = {};

    LocalShadowPassOutput output;
    if (request.atlasPlan == nullptr || !request.atlasPlan->IsValid())
    {
        output.code = LocalShadowPassCode::InvalidRequest;
        output.diagnostic = "Local shadow pass requires a valid immutable atlas plan";
        return output;
    }

    const LocalShadowAtlasPlan& plan = *request.atlasPlan;
    const LocalShadowAtlasExecutionEvidence& planEvidence =
        plan.GetExecutionEvidence();
    if (plan.GetPages().size() > std::numeric_limits<uint32>::max())
    {
        output.code = LocalShadowPassCode::InvalidRequest;
        output.diagnostic = "Local shadow atlas page count exceeds the graph contract";
        m_lastExecutionEvidence.diagnostic = output.diagnostic;
        return output;
    }
    m_lastExecutionEvidence.atlasPlanIdentity = plan.GetIdentityHash();
    m_lastExecutionEvidence.atlasGeneration = plan.GetAtlasGeneration();
    m_lastExecutionEvidence.expectedPageCount =
        static_cast<uint32>(plan.GetPages().size());
    m_lastExecutionEvidence.cpuPlanReady = planEvidence.cpuPlanReady;
    m_lastExecutionEvidence.logicalPageCapacity = planEvidence.pageCapacity;
    m_lastExecutionEvidence.plannedPhysicalLayers = planEvidence.physicalLayerCount;
    m_lastExecutionEvidence.estimatedAllocationBytes = planEvidence.estimatedAllocationBytes;

    if (!IsRequestCompatible(request, plan) || !IsGenerationCompatible(request, plan))
    {
        output.code = LocalShadowPassCode::StaleAtlasPlan;
        output.diagnostic = "Local shadow pass request does not match atlas identity or generation";
        m_lastExecutionEvidence.diagnostic = output.diagnostic;
        return output;
    }

    if (plan.GetPages().empty())
    {
        if (request.retainedAtlas)
        {
            output.code = LocalShadowPassCode::InvalidRequest;
            output.diagnostic = "A zero-page shadow plan cannot bind a retained atlas";
            m_lastExecutionEvidence.diagnostic = output.diagnostic;
            return output;
        }
        output.code = LocalShadowPassCode::NoWork;
        output.frameIdentity = plan.GetFrameIdentity();
        output.viewIdentity = plan.GetViewIdentity();
        output.lightingPlanIdentity = plan.GetLightingPlanIdentity();
        output.localShadowPlanIdentity = plan.GetLocalShadowPlanIdentity();
        output.atlasPlanIdentity = plan.GetIdentityHash();
        output.atlasGeneration = plan.GetAtlasGeneration();
        output.diagnostic = "Local shadow atlas plan selected no pages";
        return output;
    }

    const LocalShadowAtlasTextureContract& textureContract =
        plan.GetTextureContract();
    const RHITextureDesc* const textureDesc = textureContract.GetTextureDesc();
    if (!planEvidence.cpuPlanReady || !textureContract.IsValid() ||
        textureDesc == nullptr || textureDesc->arraySize != textureContract.pageCapacity)
    {
        output.code = LocalShadowPassCode::InvalidRequest;
        output.diagnostic = "Local shadow atlas plan has an invalid GPU texture contract";
        m_lastExecutionEvidence.diagnostic = output.diagnostic;
        return output;
    }

    const auto* retained = request.retainedAtlas.get();
    RHIResourceInstanceId importedId{};
    if (retained && !ValidateRetainedAtlas(graph, plan, *textureDesc, *retained, importedId))
    {
        output.code = LocalShadowPassCode::StaleAtlasPlan;
        output.diagnostic = "Retained local shadow binding does not match this graph, frame or texture";
        m_lastExecutionEvidence.diagnostic = output.diagnostic;
        return output;
    }
    const RGTextureHandle atlas = retained ? retained->atlas
        : graph.CreateTexture(*textureDesc, RenderWorkClass::Shadow);
    if (!atlas.IsValid())
    {
        output.code = LocalShadowPassCode::GraphResourceCreationFailed;
        output.diagnostic = "RenderGraph could not declare the local shadow depth atlas";
        m_lastExecutionEvidence.diagnostic = output.diagnostic;
        return output;
    }

    auto executionState = std::make_shared<ExecutionState>();
    executionState->expectedPageCount =
        static_cast<uint32>(plan.GetPages().size());
    executionState->plannedPhysicalLayers = planEvidence.physicalLayerCount;
    if (retained)
    {
        m_lastExecutionEvidence.retainedBytes = retained->reservedBytes;
        executionState->retainedInstanceId = importedId.value;
        if (retained->reused)
        {
            executionState->reuseSourceFrame = retained->sourceFrame;
            executionState->atlasResourceInstanceId.store(importedId.value, std::memory_order_relaxed);
            executionState->realizedPhysicalLayers.store(
                graph.GetTextureDesc(atlas)->arraySize, std::memory_order_relaxed);
        }
    }
    m_pendingExecutionState = executionState;

    output.code = LocalShadowPassCode::Ready;
    output.depthAtlas = atlas;
    output.frameIdentity = plan.GetFrameIdentity();
    output.viewIdentity = plan.GetViewIdentity();
    output.lightingPlanIdentity = plan.GetLightingPlanIdentity();
    output.localShadowPlanIdentity = plan.GetLocalShadowPlanIdentity();
    output.atlasPlanIdentity = plan.GetIdentityHash();
    output.atlasGeneration = plan.GetAtlasGeneration();
    output.pageResolution = textureContract.pageResolution;
    output.pageCount = executionState->expectedPageCount;
    output.pageDepthLayers.reserve(plan.GetPages().size());

    for (const LocalShadowAtlasPage& page : plan.GetPages())
    {
        RGTextureHandle pageLayer = atlas;
        pageLayer.hasSubresourceRange = true;
        pageLayer.subresourceRange = RHISubresourceRange{
            0, 1, page.pageIndex, 1, RHITextureAspect::Depth};
        output.pageDepthLayers.push_back(pageLayer);
        if (executionState->reuseSourceFrame)
            continue;

        graph.AddPass<LocalShadowPagePassData>(
            "LocalShadowAtlasPage",
            RenderGraphPassType::Graphics,
            [atlas, page, pageResolution = textureContract.pageResolution,
             recordCasters = request.recordCasters,
             declareCasterReads = request.declareCasterReads, executionState](
                RenderGraphBuilder& builder,
                LocalShadowPagePassData& data)
            {
                data.atlas = atlas;
                data.page = page;
                data.pageResolution = pageResolution;
                data.recordCasters = recordCasters;
                data.executionState = executionState;
                if (declareCasterReads && !declareCasterReads(builder, page))
                {
                    data.executionState->Fail(
                        "Local shadow page caster texture reads could not be declared");
                    return;
                }
                AddPageDepthView(builder, data);
            },
            [](const LocalShadowPagePassData& data,
               RenderGraphPassContext& context)
            {
                if (data.executionState == nullptr ||
                    data.executionState->failed.load(std::memory_order_relaxed))
                {
                    if (data.executionState != nullptr)
                    {
                        data.executionState->Fail(
                            "Local shadow page execution started after a failed preflight");
                    }
                    context.MarkExecutionFailed(
                        "Local shadow page immutable recording resources are unavailable");
                    return;
                }

                RHITexture* const atlas = context.GetTexture(data.atlas);
                RHITextureView* const depthView =
                    context.GetTextureView(data.depthView);
                if (atlas == nullptr || depthView == nullptr ||
                    depthView->GetTexture() != atlas)
                {
                    data.executionState->Fail(
                        "Local shadow atlas page could not realize its exact depth layer");
                    context.MarkExecutionFailed(
                        "Local shadow atlas page texture/view realization failed");
                    return;
                }

                const auto& range = depthView->GetSubresourceRange();
                const uint32 layers = atlas->GetArraySize();
                const uint64 id = atlas->GetResourceInstanceId().value;
                uint64 previous = 0;
                if (!id || layers != data.executionState->plannedPhysicalLayers ||
                    (data.executionState->retainedInstanceId && id != data.executionState->retainedInstanceId) ||
                    atlas->GetWidth() != data.pageResolution || atlas->GetHeight() != data.pageResolution ||
                    atlas->GetDimension() != RHITextureDimension::Texture2D ||
                    atlas->GetFormat() != RHIFormat::D32_FLOAT ||
                    data.page.pageIndex >= layers || range.baseArrayLayer != data.page.pageIndex ||
                    range.arrayLayerCount != 1 || range.baseMipLevel != 0 ||
                    range.mipLevelCount != 1 || range.aspect != RHITextureAspect::Depth ||
                    (!data.executionState->atlasResourceInstanceId.compare_exchange_strong(
                         previous, id, std::memory_order_relaxed) && previous != id))
                {
                    data.executionState->Fail("Local shadow page has the wrong physical array or depth slice");
                    context.MarkExecutionFailed("Local shadow atlas physical layer mismatch");
                    return;
                }
                data.executionState->realizedPhysicalLayers.store(layers, std::memory_order_relaxed);

                RHICommandContext& commands = context.Commands();
                RHIRenderPassDesc renderPass;
                renderPass.SetDepthStencil(
                    depthView,
                    RHILoadOp::Clear,
                    RHIStoreOp::Store,
                    RVX_LOCAL_SHADOW_CLEAR_DEPTH,
                    0);
                renderPass.SetRenderArea(
                    0, 0, data.pageResolution, data.pageResolution);
                commands.BeginRenderPass(renderPass);
                RHIViewport viewport;
                viewport.width = static_cast<float>(data.pageResolution);
                viewport.height = static_cast<float>(data.pageResolution);
                viewport.minDepth = RVX_LOCAL_SHADOW_NEAR_DEVICE_DEPTH;
                viewport.maxDepth = RVX_LOCAL_SHADOW_FAR_DEVICE_DEPTH;
                commands.SetViewport(viewport);
                RHIRect scissor;
                scissor.width = data.pageResolution;
                scissor.height = data.pageResolution;
                commands.SetScissor(scissor);

                uint32 pageDrawCount = 0;
                std::string recorderDiagnostic;
                const bool castersRecorded = !data.recordCasters ||
                    data.recordCasters(
                        commands, data.page, pageDrawCount, recorderDiagnostic);
                commands.EndRenderPass();
                if (!castersRecorded)
                {
                    data.executionState->Fail(
                        recorderDiagnostic.empty()
                            ? "Local shadow caster recorder rejected the sealed page"
                            : std::move(recorderDiagnostic));
                    context.MarkExecutionFailed(
                        "Local shadow caster recorder failed");
                    return;
                }

                data.executionState->realizedPageCount.fetch_add(
                    1U, std::memory_order_relaxed);
                data.executionState->recordedPageCount.fetch_add(
                    1U, std::memory_order_relaxed);
                data.executionState->casterDrawCount.fetch_add(
                    pageDrawCount, std::memory_order_relaxed);
            });
    }

    if (executionState->failed.load(std::memory_order_relaxed))
    {
        output.code = LocalShadowPassCode::GraphResourceCreationFailed;
        output.diagnostic = executionState->GetDiagnostic();
    }
    return output;
}

void LocalShadowPass::FinalizeGraphExecution(bool executionAccepted) noexcept
{
    if (m_pendingExecutionState == nullptr)
    {
        return;
    }

    const std::shared_ptr<ExecutionState> state = m_pendingExecutionState;
    m_lastExecutionEvidence.realizedPhysicalLayers =
        state->realizedPhysicalLayers.load(std::memory_order_relaxed);
    m_lastExecutionEvidence.atlasResourceInstanceId =
        state->atlasResourceInstanceId.load(std::memory_order_relaxed);
    if (state->reuseSourceFrame)
    {
        // Registration alone is not execution evidence. Count only logical
        // pages (not any physical array padding) after graph acceptance.
        if (executionAccepted && !state->failed.load(std::memory_order_relaxed) &&
            state->retainedInstanceId == m_lastExecutionEvidence.atlasResourceInstanceId &&
            m_lastExecutionEvidence.realizedPhysicalLayers == state->plannedPhysicalLayers)
        {
            m_lastExecutionEvidence.reuseSourceFrame = state->reuseSourceFrame;
            m_lastExecutionEvidence.reusedPageCount = state->expectedPageCount;
        }
        else
        {
            m_lastExecutionEvidence.diagnostic = "Retained local shadow graph execution was rejected";
        }
        m_pendingExecutionState.reset();
        return;
    }
    m_lastExecutionEvidence.realizedPageCount =
        state->realizedPageCount.load(std::memory_order_relaxed);
    m_lastExecutionEvidence.recordedPageCount =
        state->recordedPageCount.load(std::memory_order_relaxed);
    m_lastExecutionEvidence.casterDrawCount =
        state->casterDrawCount.load(std::memory_order_relaxed);
    m_lastExecutionEvidence.gpuResourceCreated =
        m_lastExecutionEvidence.realizedPageCount == state->expectedPageCount &&
        m_lastExecutionEvidence.atlasResourceInstanceId != 0 &&
        m_lastExecutionEvidence.realizedPhysicalLayers == state->plannedPhysicalLayers;
    m_lastExecutionEvidence.gpuCommandsRecorded =
        m_lastExecutionEvidence.recordedPageCount == state->expectedPageCount;
    m_lastExecutionEvidence.gpuExecuted = executionAccepted &&
        !state->failed.load(std::memory_order_relaxed) &&
        m_lastExecutionEvidence.gpuResourceCreated &&
        m_lastExecutionEvidence.gpuCommandsRecorded;
    m_lastExecutionEvidence.diagnostic = state->GetDiagnostic();
    if (!m_lastExecutionEvidence.gpuExecuted &&
        m_lastExecutionEvidence.diagnostic.empty())
    {
        m_lastExecutionEvidence.diagnostic =
            "Local shadow graph execution was incomplete or rejected";
    }
    m_pendingExecutionState.reset();
}

LocalShadowPassExecutionEvidence LocalShadowPass::GetLastExecutionEvidence() const
{
    return m_lastExecutionEvidence;
}

const char* GetLocalShadowPassCodeName(LocalShadowPassCode code) noexcept
{
    switch (code)
    {
        case LocalShadowPassCode::Ready: return "ready";
        case LocalShadowPassCode::NoWork: return "no-work";
        case LocalShadowPassCode::InvalidRequest: return "invalid-request";
        case LocalShadowPassCode::StaleAtlasPlan: return "stale-atlas-plan";
        case LocalShadowPassCode::GraphResourceCreationFailed:
            return "graph-resource-creation-failed";
        default: return "unknown";
    }
}
} // namespace RVX
