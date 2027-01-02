/**
 * @file RenderContext.cpp
 * @brief Render context implementation
 */

#include "Render/Context/RenderContext.h"
#include "Context/RenderFrameTimingOwner.h"
#include "Core/Assert.h"
#include "Core/Log.h"
#include "Graph/RenderSetupRecorder.h"
#include "RHI_BackendFactory/RHIBackendFactory.h"
#include "Resources/RenderSubmissionTracker.h"

#include <algorithm>
#include <optional>

namespace RVX
{

RenderContext::RenderContext() = default;

RenderContext::~RenderContext()
{
    Shutdown();
}

bool RenderContext::Initialize(const RenderContextConfig& config,
                               const HAL::NativeSurfaceDesc& initialSurface)
{
    if (m_initialized)
    {
        RVX_CORE_WARN("RenderContext already initialized");
        return true;
    }
    if (!IsSwapChainConfigValid(config.swapChain))
    {
        RVX_CORE_ERROR("RenderContext: Invalid swap-chain presentation policy");
        return false;
    }

    m_config = config;

    RVX_CORE_INFO("RenderContext initializing with backend: {}", ToString(config.backendType));

    // Create RHI device
    RHIDeviceDesc deviceDesc;
    deviceDesc.initialSurface = initialSurface;
    deviceDesc.enableDebugLayer = config.enableValidation;
    deviceDesc.enableGPUValidation = config.enableGPUValidation;
    deviceDesc.allowSoftwareAdapter = config.allowSoftwareAdapter;
    deviceDesc.applicationName = config.appName;

    m_device = CreateRHIDevice(config.backendType, deviceDesc);
    if (!m_device)
    {
        RVX_CORE_ERROR("RenderContext: Failed to create RHI device");
        return false;
    }

    RVX_CORE_INFO("RenderContext: Created device - Adapter: {}", 
                  m_device->GetCapabilities().adapterName);

    // Initialize frame synchronizer
    uint32_t frameCount = std::min(config.frameBuffering, RVX_MAX_FRAME_COUNT);
    if (!m_frameSynchronizer.Initialize(m_device.get(), frameCount))
    {
        RVX_CORE_ERROR("RenderContext: Failed to initialize frame synchronizer");
        m_device.reset();
        return false;
    }

    // Create command contexts
    CreateCommandContexts();

    // Timestamp timing is optional telemetry. Unsupported or failed query
    // setup must never prevent a functional rendering context from starting.
    m_frameTiming = std::make_unique<RenderFrameTimingOwner>();
    static_cast<void>(m_frameTiming->Initialize(
        m_device.get(), m_frameSynchronizer.GetFrameCount()));

    // Check async compute support
    m_supportsAsyncCompute = m_device->GetCapabilities().supportsAsyncCompute;
    RVX_CORE_INFO("RenderContext: Async compute support: {}", m_supportsAsyncCompute ? "yes" : "no");

    m_initialized = true;
    m_frameActive = false;
    m_frameReadyToPresent = false;
    m_queueSubmissionPending = false;
    m_graphicsContextRecording = false;
    m_pendingGraphicsGateway.Reset();
    m_frameIndex = 0;
    m_frameNumber = 0;
    m_surface = {};
    m_deferredResize = {};
    m_shutdownNativeValidation = {};

    RVX_CORE_INFO("RenderContext initialized successfully");
    return true;
}

void RenderContext::Shutdown(bool waitForIdle)
{
    if (!m_initialized)
        return;

    RVX_CORE_DEBUG("RenderContext shutting down...");

    if (m_pendingGraphExecution)
    {
        static_cast<void>(m_pendingGraphExecution->AbortUnsubmitted());
        m_pendingGraphExecution.reset();
    }

    const bool drained = waitForIdle && WaitIdle();

    if (m_frameTiming)
    {
        m_frameTiming->Shutdown(!drained);
        m_frameTiming.reset();
    }

    for (std::unique_ptr<RenderGraphExecution>& execution :
         m_inFlightGraphExecutions)
    {
        if (!execution)
            continue;
        if (drained)
            static_cast<void>(execution->Retire());
        else
            static_cast<void>(execution->MarkDeviceLost());
        execution.reset();
    }

    // Destroy resources in reverse order
    DestroyCommandContexts();
    m_swapChain.Reset();
    // RenderContext already performed the normal wait above. Device-loss and
    // timeout teardown deliberately skip all completion waits.
    m_frameSynchronizer.Shutdown(false);
    if (m_device)
    {
        // Capture after every owned RHI child has been destroyed so validation
        // emitted by command-context, swap-chain, or synchronization teardown
        // remains observable after the device object itself is gone.
        m_shutdownNativeValidation =
            m_device->GetNativeValidationDiagnostics();
    }
    m_device.reset();

    m_initialized = false;
    m_frameActive = false;
    m_frameReadyToPresent = false;
    m_queueSubmissionPending = false;
    m_graphicsContextRecording = false;
    m_pendingQueuePlan = {};
    m_pendingQueueContexts.clear();
    m_pendingGraphicsGateway.Reset();
    m_surface = {};
    m_deferredResize = {};

    RVX_CORE_INFO("RenderContext shutdown complete");
}

bool RenderContext::CreateSwapChain(const HAL::NativeSurfaceDesc& surface)
{
    if (!m_device)
    {
        RVX_CORE_ERROR("RenderContext: Cannot create swap chain without device");
        return false;
    }

    const RHIBackendType backend = m_device->GetBackendType();
    if (!IsNativeSurfaceValidFor(surface, backend) ||
        !IsSwapChainConfigValid(m_config.swapChain))
    {
        RVX_CORE_ERROR("RenderContext: Invalid native surface for {}", ToString(backend));
        return false;
    }

    if (m_swapChain && surface.generation <= m_surface.generation)
    {
        RVX_CORE_WARN("RenderContext: Ignoring stale surface generation {} (current {})",
                      surface.generation,
                      m_surface.generation);
        return false;
    }

    if (m_swapChain &&
        !m_device->SupportsSurfaceRebind(m_surface, surface))
    {
        RVX_CORE_WARN(
            "RenderContext: Surface replacement requires device recreation for {}",
            ToString(backend));
        return false;
    }

    // Destroy existing swap chain
    if (m_swapChain)
    {
        if (!WaitForSurfaceGeneration())
        {
            RVX_CORE_ERROR("RenderContext: Surface generation completion was lost");
            return false;
        }
        m_swapChain.Reset();
        m_surface = {};
    }

    RHISwapChainDesc swapChainDesc;
    swapChainDesc.surface = surface;
    swapChainDesc.config = m_config.swapChain;
    swapChainDesc.bufferCount = m_config.frameBuffering + 1;  // One extra for presentation
    swapChainDesc.debugName = "MainSwapChain";

    m_swapChain = m_device->CreateSwapChain(swapChainDesc);
    if (!m_swapChain)
    {
        RVX_CORE_ERROR("RenderContext: Failed to create swap chain");
        return false;
    }

    m_surface = surface;
    m_deferredResize = {};
    RVX_CORE_INFO("RenderContext: Created swap chain {}x{}",
                  surface.width,
                  surface.height);
    return true;
}

HAL::NativeSurfaceUpdateKind RenderContext::ClassifyNativeSurfaceUpdate(
    const HAL::NativeSurfaceDesc& surface) const noexcept
{
    using Kind = HAL::NativeSurfaceUpdateKind;
    const auto& prior = m_deferredResize;
    if (prior.generation != 0)
    {
        if (surface.generation < prior.generation)
        {
            return Kind::Reject;
        }
        if (surface.generation == prior.generation && prior.generation > m_surface.generation)
        {
            return HAL::HasSameNativeSurfaceProperties(prior, surface) ? Kind::Resize : Kind::Reject;
        }
        // A scale-only successor cannot acknowledge a deferred native
        // operation or the first clear of an already resized generation.
        if (surface.generation > prior.generation && surface.IsValid() &&
            HAL::HasSameNativeSurfaceBinding(prior, surface))
        {
            return Kind::Resize;
        }
    }
    const Kind kind = HAL::ClassifyNativeSurfaceUpdate(m_surface, surface);
    if (kind == Kind::MetadataOnly &&
        (!m_swapChain || m_swapChain->NeedsSurfaceRebuild() || m_swapChain->GetBufferCount() == 0 ||
         m_swapChain->GetWidth() != surface.width || m_swapChain->GetHeight() != surface.height))
    {
        return Kind::Resize;
    }
    return kind;
}

bool RenderContext::UpdateSurfaceMetadata(const HAL::NativeSurfaceDesc& surface)
{
    if (!m_device || !m_swapChain || m_frameActive || HasAcquiredPresentationImage() ||
        !IsNativeSurfaceValidFor(surface, m_device->GetBackendType()) ||
        ClassifyNativeSurfaceUpdate(surface) != HAL::NativeSurfaceUpdateKind::MetadataOnly ||
        m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
    {
        return false;
    }
    m_surface = surface;
    return true;
}

bool RenderContext::ResizeSwapChain(const HAL::NativeSurfaceDesc& surface)
{
    return TryResizeSwapChain(surface) == RHISwapChainResizeResult::Applied;
}

bool RenderContext::ResizeSwapChain(uint32_t width, uint32_t height)
{
    return TryResizeSwapChain(width, height) == RHISwapChainResizeResult::Applied;
}

RHISwapChainResizeResult RenderContext::TryResizeSwapChain(const HAL::NativeSurfaceDesc& surface)
{
    if (!m_swapChain || !m_device || !IsNativeSurfaceValidFor(surface, m_device->GetBackendType()))
    {
        RVX_CORE_ERROR("RenderContext: Invalid native surface resize update");
        return RHISwapChainResizeResult::Failed;
    }
    if (surface.generation < m_deferredResize.generation ||
        ClassifyNativeSurfaceUpdate(surface) != HAL::NativeSurfaceUpdateKind::Resize)
    {
        RVX_CORE_WARN("RenderContext: Surface update does not require a native resize");
        return RHISwapChainResizeResult::Failed;
    }

    const auto result = TryResizeSwapChain(surface.width, surface.height);
    if (result == RHISwapChainResizeResult::Applied)
    {
        m_surface = surface;
        m_deferredResize = {};
    }
    else if (result == RHISwapChainResizeResult::Retry)
    {
        m_deferredResize = surface;
    }
    return result;
}

RHISwapChainResizeResult RenderContext::TryResizeSwapChain(uint32 width, uint32 height)
{
    if (!m_swapChain || !m_device || !width || !height ||
        m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
    {
        return RHISwapChainResizeResult::Failed;
    }
    if (!WaitForSurfaceGeneration())
    {
        RVX_CORE_ERROR("RenderContext: Swap-chain resize completion was lost");
        return RHISwapChainResizeResult::Failed;
    }

    const auto outcome = m_swapChain->Resize(width, height);
    if (m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
    {
        return RHISwapChainResizeResult::Failed;
    }
    if (outcome != RHISwapChainResizeResult::Applied)
    {
        return outcome;
    }
    // Acquiring an image here would consume platform-owned presentation state.
    // Backends must validate native buffers/views before reporting Applied.
    if (m_swapChain->NeedsSurfaceRebuild() || m_swapChain->GetBufferCount() == 0 ||
        m_swapChain->GetWidth() != width || m_swapChain->GetHeight() != height)
    {
        return RHISwapChainResizeResult::Retry;
    }

    m_surface.width = width;
    m_surface.height = height;
    return RHISwapChainResizeResult::Applied;
}

bool RenderContext::BeginFrame()
{
    if (m_frameActive)
    {
        RVX_CORE_WARN("RenderContext: BeginFrame called while frame already active");
        return false;
    }

    if (!m_initialized || !m_device)
    {
        RVX_CORE_WARN("RenderContext: BeginFrame called before initialization");
        return false;
    }
    if (HasAcquiredPresentationImage())
    {
        RVX_CORE_ERROR(
            "RenderContext: BeginFrame rejected while a presentation image remains acquired");
        return false;
    }

    m_frameReadyToPresent = false;

    std::optional<ScopedRenderSetupMeasurement> timing;
    timing.emplace("Frame.WaitForSlot");
    // Wait for this frame slot to be available
    if (!m_frameSynchronizer.WaitForFrame(m_frameIndex))
    {
        if (m_frameTiming)
        {
            m_frameTiming->DiscardFrame(m_frameIndex, true);
        }
        RVX_CORE_ERROR("RenderContext: Frame slot {} completion was lost", m_frameIndex);
        return false;
    }
    timing.emplace("Frame.PollTiming");
    PollFrameTiming();
    timing.emplace("Frame.RetireGraph");
    if (m_inFlightGraphExecutions[m_frameIndex])
    {
        static_cast<void>(
            m_inFlightGraphExecutions[m_frameIndex]->Retire());
        m_inFlightGraphExecutions[m_frameIndex].reset();
    }
    m_inFlightQueueContexts[m_frameIndex].clear();

    // Begin device frame
    timing.emplace("Frame.DeviceBegin");
    m_device->BeginFrame();
    // Fence waits and deferred retirement polling can fail during BeginFrame.
    // Do not reset a command buffer or start a timing sample on a failed slot.
    if (m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        return false;

    timing.emplace("Frame.ResetContext");
    // Reset and begin the command context for this frame
    RHICommandContext* ctx = GetGraphicsContext();
    if (!ctx)
    {
        RVX_CORE_ERROR("RenderContext: No Graphics command context for frame {}", m_frameIndex);
        m_device->EndFrame();
        return false;
    }
    ctx->Reset();
    ctx->Begin();
    if (m_frameTiming)
    {
        m_frameTiming->BeginFrame(m_frameIndex, *ctx);
    }

    m_frameActive = true;
    m_graphicsContextRecording = true;
    return true;
}

bool RenderContext::AdoptQueueSubmission(
    RHIQueueSubmissionPlan plan,
    std::vector<RHICommandContextRef> ownedContexts)
{
    size_t plannedContextCount = 0;
    for (const RHIQueueSubmissionBatch& batch : plan.batches)
    {
        plannedContextCount += batch.contexts.size();
    }
    const bool ownsEveryContext =
        ownedContexts.size() == plannedContextCount &&
        std::all_of(
            plan.batches.begin(),
            plan.batches.end(),
            [&ownedContexts](const RHIQueueSubmissionBatch& batch)
            {
                return std::all_of(
                    batch.contexts.begin(),
                    batch.contexts.end(),
                    [&ownedContexts](RHICommandContext* context)
                    {
                        return std::any_of(
                            ownedContexts.begin(),
                            ownedContexts.end(),
                            [context](const RHICommandContextRef& owned)
                            {
                                return owned.Get() == context;
                            });
                    });
            });
    RHICommandContext* graphicsPrelude =
        m_frameIndex < RVX_MAX_FRAME_COUNT
            ? m_graphicsContexts[m_frameIndex].Get()
            : nullptr;
    const bool graphicsPreludeValid = graphicsPrelude != nullptr &&
        graphicsPrelude->GetQueueType() == RHICommandQueueType::Graphics;
    const bool queueSubmissionSupported = m_device != nullptr &&
        m_device->GetCapabilities().supportsQueueSubmissionPlan;
    const RHIQueueSubmissionPlanValidationResult planValidation =
        ValidateRHIQueueSubmissionPlan(plan);
    const bool planValid = static_cast<bool>(planValidation);
    if (!m_frameActive || m_queueSubmissionPending || !m_device ||
        !m_graphicsContextRecording || !graphicsPreludeValid ||
        !queueSubmissionSupported || !planValid || !ownsEveryContext)
    {
        RVX_CORE_ERROR(
            "RenderContext: Queue submission adoption rejected "
            "(frameActive={}, pending={}, device={}, recording={}, "
            "graphicsPrelude={}, capability={}, plan={}, ownership={})",
            m_frameActive,
            m_queueSubmissionPending,
            m_device != nullptr,
            m_graphicsContextRecording,
            graphicsPreludeValid,
            queueSubmissionSupported,
            planValid,
            ownsEveryContext);
        return false;
    }

    RHICommandContextRef graphicsGateway =
        m_device->CreateCommandContext(RHICommandQueueType::Graphics);
    if (!graphicsGateway ||
        graphicsGateway->GetQueueType() != RHICommandQueueType::Graphics)
    {
        RVX_CORE_ERROR(
            "RenderContext: Failed to create the terminal Graphics gateway context");
        return false;
    }

    // Wrap the graph-owned DAG in two Graphics batches. The prelude orders any
    // work recorded before RenderGraph against every graph root. The gateway
    // remains recording after adoption so capture/readback work is guaranteed
    // to execute after the graph terminal and becomes the only frame-fence and
    // presentation terminal.
    RHIQueueSubmissionPlan augmentedPlan;
    augmentedPlan.batches.reserve(plan.batches.size() + 2u);

    RHIQueueSubmissionBatch preludeBatch;
    preludeBatch.queueType = RHICommandQueueType::Graphics;
    preludeBatch.contexts.push_back(graphicsPrelude);
    augmentedPlan.batches.push_back(std::move(preludeBatch));

    for (RHIQueueSubmissionBatch& sourceBatch : plan.batches)
    {
        RHIQueueSubmissionBatch batch;
        batch.queueType = sourceBatch.queueType;
        batch.contexts = std::move(sourceBatch.contexts);
        batch.prerequisiteBatchIndices.reserve(
            sourceBatch.prerequisiteBatchIndices.size() + 1u);
        for (uint32 prerequisite : sourceBatch.prerequisiteBatchIndices)
        {
            batch.prerequisiteBatchIndices.push_back(prerequisite + 1u);
        }
        if (sourceBatch.prerequisiteBatchIndices.empty())
        {
            batch.prerequisiteBatchIndices.push_back(0u);
        }
        augmentedPlan.batches.push_back(std::move(batch));
    }

    RHIQueueSubmissionBatch gatewayBatch;
    gatewayBatch.queueType = RHICommandQueueType::Graphics;
    gatewayBatch.contexts.push_back(graphicsGateway.Get());
    gatewayBatch.prerequisiteBatchIndices.push_back(
        plan.terminalGraphicsBatchIndex + 1u);
    augmentedPlan.batches.push_back(std::move(gatewayBatch));
    augmentedPlan.terminalGraphicsBatchIndex =
        static_cast<uint32>(augmentedPlan.batches.size() - 1u);

    const RHIQueueSubmissionPlanValidationResult augmentedValidation =
        ValidateRHIQueueSubmissionPlan(augmentedPlan);
    if (!augmentedValidation)
    {
        RVX_CORE_ERROR(
            "RenderContext: Invalid framed queue submission plan: {}",
            augmentedValidation.message);
        return false;
    }

    std::vector<RHICommandContextRef> augmentedOwnedContexts;
    augmentedOwnedContexts.reserve(ownedContexts.size() + 2u);
    augmentedOwnedContexts.push_back(m_graphicsContexts[m_frameIndex]);
    for (RHICommandContextRef& context : ownedContexts)
    {
        augmentedOwnedContexts.push_back(std::move(context));
    }
    augmentedOwnedContexts.push_back(graphicsGateway);

    graphicsPrelude->End();
    m_graphicsContextRecording = false;
    graphicsGateway->Reset();
    graphicsGateway->Begin();

    m_pendingQueuePlan = std::move(augmentedPlan);
    m_pendingQueueContexts = std::move(augmentedOwnedContexts);
    m_pendingGraphicsGateway = std::move(graphicsGateway);
    m_queueSubmissionPending = true;
    m_graphicsContextRecording = true;
    return true;
}

bool RenderContext::AdoptRenderGraphExecution(
    RenderGraphExecution&& execution)
{
    if (!m_frameActive || m_pendingGraphExecution ||
        execution.GetState() != RenderGraphExecutionState::Recorded)
    {
        return false;
    }

    auto ownedExecution =
        std::make_unique<RenderGraphExecution>(std::move(execution));
    if (ownedExecution->HasQueueSubmissionPlan())
    {
        RHIQueueSubmissionPlan plan;
        std::vector<RHICommandContextRef> ownedContexts;
        if (!ownedExecution->TakeQueueSubmission(plan, ownedContexts) ||
            !AdoptQueueSubmission(
                std::move(plan), std::move(ownedContexts)))
        {
            return false;
        }
    }

    if (!ownedExecution->MarkAdopted())
    {
        return false;
    }
    m_pendingGraphExecution = std::move(ownedExecution);
    return true;
}

GPUCompletionPoint RenderContext::EndFrame()
{
    if (!m_frameActive)
    {
        RVX_CORE_WARN("RenderContext: EndFrame called without BeginFrame");
        m_frameReadyToPresent = false;
        return {};
    }

    // End the command context
    RHICommandContext* ctx = GetGraphicsContext();
    if (ctx && m_graphicsContextRecording)
    {
        if (m_frameTiming)
        {
            m_frameTiming->EndFrame(m_frameIndex, *ctx);
        }
        ctx->End();
        m_graphicsContextRecording = false;
    }

    // Submit commands
    GPUCompletionPoint submittedPoint;
    if (m_device && m_queueSubmissionPending)
    {
        submittedPoint =
            m_frameSynchronizer.SubmitQueuePlan(m_pendingQueuePlan);
        if (submittedPoint.domain == GPUQueueDomain::Graphics &&
            submittedPoint.value != 0)
        {
            m_inFlightQueueContexts[m_frameIndex] =
                std::move(m_pendingQueueContexts);
        }
        else
        {
            m_pendingQueueContexts.clear();
        }
        m_pendingQueuePlan = {};
        m_queueSubmissionPending = false;
        m_pendingGraphicsGateway.Reset();
    }
    else if (m_device && ctx)
    {
        submittedPoint = m_frameSynchronizer.SubmitGraphics(ctx);
    }
    if (submittedPoint.domain == GPUQueueDomain::Graphics &&
        submittedPoint.value != 0)
    {
        if (m_frameTiming)
        {
            m_frameTiming->MarkSubmitted(m_frameIndex, submittedPoint);
        }
        m_frameSynchronizer.SignalFrame(m_frameIndex, submittedPoint);
        if (m_pendingGraphExecution)
        {
            GPUCompletionToken completion;
            const bool tokenValid =
                InsertGPUCompletionPoint(completion, submittedPoint);
            const bool committed = tokenValid &&
                m_pendingGraphExecution->Commit(completion);
            if (!committed)
            {
                RVX_CORE_ERROR(
                    "RenderContext: RenderGraph execution rejected terminal completion token");
                if (m_device &&
                    m_device->QueryRuntimeStatus() ==
                        RHIDeviceRuntimeStatus::Ready)
                {
                    m_device->WaitIdle();
                }
                static_cast<void>(
                    m_pendingGraphExecution->MarkDeviceLost());
                m_pendingGraphExecution.reset();
            }
            else
            {
                RVX_ASSERT_MSG(
                    !m_inFlightGraphExecutions[m_frameIndex],
                    "Frame slot still owns a prior RenderGraph execution");
                m_inFlightGraphExecutions[m_frameIndex] =
                    std::move(m_pendingGraphExecution);
            }
        }
    }
    else
    {
        if (m_frameTiming)
        {
            const bool deviceLost = m_device &&
                m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready;
            m_frameTiming->DiscardFrame(m_frameIndex, deviceLost);
        }
        if (m_pendingGraphExecution)
        {
            if (m_device &&
                m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
            {
                static_cast<void>(m_pendingGraphExecution->MarkDeviceLost());
            }
            else
            {
                static_cast<void>(
                    m_pendingGraphExecution->AbortUnsubmitted());
            }
            m_pendingGraphExecution.reset();
        }
    }

    // End device frame
    if (m_device)
    {
        m_device->EndFrame();
    }

    m_frameActive = false;
    m_frameReadyToPresent =
        submittedPoint.domain == GPUQueueDomain::Graphics && submittedPoint.value != 0;
    return submittedPoint;
}

bool RenderContext::AbortFrame()
{
    if (!m_frameActive)
    {
        if (HasAcquiredPresentationImage())
        {
            RVX_CORE_ERROR(
                "RenderContext: cannot abort an inactive frame that still owns a presentation image");
            return false;
        }
        return true;
    }

    RHICommandContext* context = GetGraphicsContext();
    const bool presentationImageAcquired =
        m_swapChain && m_swapChain->HasAcquiredPresentationImage();
    bool retirementRecorded = !presentationImageAcquired;
    if (presentationImageAcquired && context && m_graphicsContextRecording)
    {
        retirementRecorded =
            m_swapChain->RecordAbortPresentationImageRetirement(*context);
    }

    if (context)
    {
        if (m_graphicsContextRecording)
        {
            context->End();
        }
    }
    m_graphicsContextRecording = false;
    if (m_frameTiming)
    {
        m_frameTiming->DiscardFrame(m_frameIndex, false);
    }
    const bool hadPendingQueueSubmission = m_queueSubmissionPending;
    if (m_pendingGraphExecution)
    {
        static_cast<void>(m_pendingGraphExecution->AbortUnsubmitted());
        m_pendingGraphExecution.reset();
    }

    bool presentationImageRetired = !presentationImageAcquired;
    if (presentationImageAcquired && retirementRecorded && m_device && context)
    {
        const GPUCompletionPoint retirementPoint =
            m_frameSynchronizer.SubmitGraphics(context);
        if (retirementPoint.domain == GPUQueueDomain::Graphics &&
            retirementPoint.value != 0)
        {
            m_frameSynchronizer.SignalFrame(m_frameIndex, retirementPoint);
            if (hadPendingQueueSubmission)
            {
                m_inFlightQueueContexts[m_frameIndex] =
                    std::move(m_pendingQueueContexts);
            }
            const RHIPresentResult presentResult = m_swapChain->Present();
            presentationImageRetired = presentResult != RHIPresentResult::Failed &&
                !HasAcquiredPresentationImage() &&
                m_device->QueryRuntimeStatus() ==
                RHIDeviceRuntimeStatus::Ready;
            if (presentationImageRetired)
            {
                m_frameIndex =
                    (m_frameIndex + 1) % m_frameSynchronizer.GetFrameCount();
                ++m_frameNumber;
            }
        }
    }

    m_queueSubmissionPending = false;
    m_pendingQueuePlan = {};
    m_pendingQueueContexts.clear();
    m_pendingGraphicsGateway.Reset();

    if (m_device)
    {
        // A failed acquired-image retirement leaves the reset native frame
        // fence intentionally unsubmitted. The render runtime must terminate
        // instead of reusing an unconsumed binary acquire semaphore.
        if (presentationImageRetired)
        {
            m_device->EndFrame();
        }
    }
    m_frameActive = false;
    m_frameReadyToPresent = false;
    if (!presentationImageRetired)
    {
        RVX_CORE_ERROR(
            "RenderContext: failed to retire the presentation image acquired by an abandoned frame");
    }
    return presentationImageRetired;
}

bool RenderContext::HasAcquiredPresentationImage() const noexcept
{
    return m_swapChain && m_swapChain->HasAcquiredPresentationImage();
}

RHIPresentResult RenderContext::Present()
{
    return PresentForFrame(0);
}

RHIPresentResult RenderContext::PresentForFrame(uint64 frameSequence)
{
    if (!m_frameReadyToPresent)
    {
        RVX_CORE_WARN("RenderContext: Present called without a completed frame submission");
        return RHIPresentResult::Failed;
    }

    const RHIPresentResult result =
        m_swapChain ? m_swapChain->PresentForFrame(frameSequence, m_surface.generation)
                    : RHIPresentResult::NotPresented;

    // Advance frame index
    m_frameIndex = (m_frameIndex + 1) % m_frameSynchronizer.GetFrameCount();
    m_frameNumber++;
    m_frameReadyToPresent = false;
    return result;
}

bool RenderContext::NeedsSwapChainRecreation() const noexcept
{
    return m_swapChain && m_swapChain->NeedsSurfaceRebuild();
}

bool RenderContext::WaitIdle()
{
    bool completionVerified = false;
    if (m_device &&
        m_device->QueryRuntimeStatus() == RHIDeviceRuntimeStatus::Ready)
    {
        completionVerified = m_frameSynchronizer.WaitForAllFrames();
        if (m_device->QueryRuntimeStatus() == RHIDeviceRuntimeStatus::Ready)
        {
            // Native idle protects resource destruction even if the frame
            // tracker cannot prove a particular submission completed.
            m_device->WaitIdle();
        }
        completionVerified = completionVerified &&
            m_device->QueryRuntimeStatus() == RHIDeviceRuntimeStatus::Ready;
    }
    if (!completionVerified)
    {
        if (m_frameTiming)
        {
            m_frameTiming->MarkAllLost();
        }
        return false;
    }

    PollFrameTiming();
    return true;
}

bool RenderContext::DrainForShutdown()
{
    return WaitIdle() && !m_frameActive && !HasAcquiredPresentationImage() &&
           RetireCompletedFrameGraphExecutions();
}

bool RenderContext::BindSubmittedFrameTiming(
    GPUCompletionPoint submittedPoint,
    uint64 sourceFrameSequence) noexcept
{
    return m_frameTiming &&
        m_frameTiming->BindSubmittedFrame(submittedPoint, sourceFrameSequence);
}

void RenderContext::PollFrameTiming() noexcept
{
    if (!m_frameTiming || !m_device)
    {
        return;
    }

    if (m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
    {
        m_frameTiming->MarkAllLost();
        return;
    }

    const uint32 frameCount = m_frameSynchronizer.GetFrameCount();
    for (uint32 frameIndex = 0; frameIndex < frameCount; ++frameIndex)
    {
        const GPUCompletionPoint point =
            m_frameSynchronizer.GetFrameCompletionPoint(frameIndex);
        if (point.domain == GPUQueueDomain::Graphics && point.value != 0 &&
            m_frameSynchronizer.IsFrameComplete(frameIndex))
        {
            m_frameTiming->DrainCompletedSlot(frameIndex, point);
        }
    }
}

bool RenderContext::ConsumeGpuFrameTimingSamples(
    RenderGpuFrameTimingSampleBatch& outSamples) noexcept
{
    outSamples = {};
    return m_frameTiming && m_frameTiming->ConsumeCompletedSamples(outSamples);
}

const RenderGpuFrameTimingDiagnostics&
RenderContext::GetGpuFrameTimingDiagnostics() const noexcept
{
    if (m_frameTiming)
    {
        return m_frameTiming->GetDiagnostics();
    }

    static const RenderGpuFrameTimingDiagnostics unavailable = []
    {
        RenderGpuFrameTimingDiagnostics diagnostics;
        diagnostics.terminalCriticalPathMilliseconds =
            DiagnosticValue<float64>::Unavailable(
                "RenderContext frame timing has not been initialized.");
        return diagnostics;
    }();
    return unavailable;
}

RHICommandContext* RenderContext::GetGraphicsContext() const
{
    if (m_queueSubmissionPending && m_pendingGraphicsGateway)
    {
        return m_pendingGraphicsGateway.Get();
    }
    if (m_frameIndex >= RVX_MAX_FRAME_COUNT)
        return nullptr;
    return m_graphicsContexts[m_frameIndex].Get();
}

RHICommandContext* RenderContext::GetComputeContext() const
{
    if (!m_supportsAsyncCompute || m_frameIndex >= RVX_MAX_FRAME_COUNT)
        return nullptr;
    return m_computeContexts[m_frameIndex].Get();
}

RHITexture* RenderContext::GetCurrentBackBuffer() const
{
    if (!m_swapChain)
        return nullptr;
    return m_swapChain->GetCurrentBackBuffer();
}

RHITextureView* RenderContext::GetCurrentBackBufferView() const
{
    if (!m_swapChain)
        return nullptr;
    return m_swapChain->GetCurrentBackBufferView();
}

void RenderContext::CreateCommandContexts()
{
    if (!m_device)
        return;

    uint32_t frameCount = m_frameSynchronizer.GetFrameCount();
    for (uint32_t i = 0; i < frameCount; ++i)
    {
        // Create graphics context
        m_graphicsContexts[i] = m_device->CreateCommandContext(RHICommandQueueType::Graphics);
        if (!m_graphicsContexts[i])
        {
            RVX_CORE_ERROR("RenderContext: Failed to create graphics context for frame {}", i);
        }

        // Create compute context if async compute is supported
        if (m_device->GetCapabilities().supportsAsyncCompute)
        {
            m_computeContexts[i] = m_device->CreateCommandContext(RHICommandQueueType::Compute);
            if (!m_computeContexts[i])
            {
                RVX_CORE_WARN("RenderContext: Failed to create compute context for frame {}", i);
            }

        }
    }
}

void RenderContext::DestroyCommandContexts()
{
    for (uint32_t i = 0; i < RVX_MAX_FRAME_COUNT; ++i)
    {
        m_graphicsContexts[i].Reset();
        m_computeContexts[i].Reset();
        m_inFlightQueueContexts[i].clear();
    }
    m_pendingQueuePlan = {};
    m_pendingQueueContexts.clear();
    m_pendingGraphicsGateway.Reset();
    m_queueSubmissionPending = false;
    m_graphicsContextRecording = false;
}

bool RenderContext::WaitForSurfaceGeneration()
{
    if (m_frameActive || m_queueSubmissionPending || m_pendingGraphExecution)
    {
        RVX_CORE_ERROR(
            "RenderContext: Cannot retire a surface generation while frame recording is active");
        return false;
    }

    if (!m_frameSynchronizer.WaitForAllFrames())
    {
        return false;
    }

    // Frame completion points are signalled when the render command plan is
    // submitted, before the subsequent swap-chain Present call. Native
    // presentation may therefore still own a back buffer after every frame
    // point has completed. Until RHISwapChain exposes a backend-neutral
    // present-completion token, an infrequent surface replacement must drain
    // the device before releasing any presentation resource.
    if (m_device &&
        m_device->GetCapabilities().queueTopology.completionMode ==
            RHIQueueCompletionMode::NativeTimeline)
    {
        m_device->WaitIdle();
        if (m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            RVX_CORE_ERROR(
                "RenderContext: Native presentation completion was lost while retiring a surface generation");
            return false;
        }
    }

    return RetireCompletedFrameGraphExecutions();
}

void RenderContext::PollCompletedFrameGraphExecutions() noexcept
{
    if (!m_frameSynchronizer.m_submissionTracker)
        return;
    // SignalFrame and Commit both use the exact terminal graphics submission
    // after the queue join. Poll each slot separately: the next frame may
    // never arrive to reclaim a completed graph's last staging reference.
    for (uint32 slot = 0; slot < m_frameSynchronizer.GetFrameCount(); ++slot)
    {
        auto& execution = m_inFlightGraphExecutions[slot];
        if (!execution)
            continue;
        const auto point = m_frameSynchronizer.GetFrameCompletionPoint(slot);
        if (point.domain == GPUQueueDomain::Graphics && point.value != 0 &&
            m_frameSynchronizer.IsFrameComplete(slot) && execution->Retire())
        {
            execution.reset();
            m_inFlightQueueContexts[slot].clear();
        }
    }
}

bool RenderContext::RetireCompletedFrameGraphExecutions()
{
    // Imported swap-chain textures and views remain owned by the graph until
    // the frame retires. Release them before destroying the native surface.
    for (uint32 slot = 0; slot < RVX_MAX_FRAME_COUNT; ++slot)
    {
        if (m_inFlightGraphExecutions[slot])
        {
            if (!m_inFlightGraphExecutions[slot]->Retire())
            {
                RVX_CORE_ERROR(
                    "RenderContext: Frame slot {} rejected completed graph retirement",
                    slot);
                return false;
            }
            m_inFlightGraphExecutions[slot].reset();
        }
        m_inFlightQueueContexts[slot].clear();
    }

    return true;
}

} // namespace RVX
