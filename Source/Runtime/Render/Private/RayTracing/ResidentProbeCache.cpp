#include "RayTracing/ResidentProbeCache.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace RVX
{
namespace
{
    constexpr uint32 RVX_TILES_PER_SITE = 1024;
    constexpr float32 RVX_REFERENCE_POWER = 20.0f;

    RHIBufferDesc Describe(uint32 count, const char* name)
    {
        RHIBufferDesc desc;
        desc.size = uint64{count} * sizeof(ResidentProbeCache::Word);
        desc.stride = sizeof(ResidentProbeCache::Word);
        desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource |
                     RHIBufferUsage::UnorderedAccess;
        desc.debugName = name;
        return desc;
    }

    bool Valid(const ResidentProbeTarget& t)
    {
        return t.world && t.geometry && t.lighting && t.viewEpoch && t.surface &&
               std::isfinite(t.power) && t.power >= 0 && t.power <= 40 &&
               std::all_of(t.lightPosition.begin(), t.lightPosition.end(),
                           [](float32 v) { return std::isfinite(v); });
    }
}

// Execution callbacks and cache operations share the render owner. The
// observer never holds the cache or tries to influence submission.
struct ResidentProbeCache::Receipt final : IRenderGraphExecutionTerminalObserver
{
    GPUCompletionPoint point{};
    void OnRenderGraphSubmitted(const GPUCompletionToken& token) noexcept override
    {
        if (token.count == 1)
            point = token.points[0];
    }
    void OnRenderGraphAborted() noexcept override { point = {}; }
    void OnRenderGraphDeviceLost() noexcept override { point = {}; }
    void OnRenderGraphRetired() noexcept override {}
};

ResidentProbeCache::ResidentProbeCache(IRHIDevice& device, RenderSubmissionTracker& tracker,
                                       ResidentProbeKernels kernels, const Grid& positions,
                                       Schedule schedule)
    : m_device(device), m_tracker(tracker), m_kernels(std::move(kernels)), m_positions(positions),
      m_schedule(schedule)
{
}

void ResidentProbeCache::Invalidate()
{
    m_recording.reset();
    m_candidate.reset();
    m_ready = false;
    m_scheduled = 0;
    m_limit = RVX_SITES;
    m_classifying = false;
    m_speculated = false;
    m_status.Reset();
    m_statusPoint = {};
    m_tlas = {};
    m_target = {};
    // The execution still owns all imports and submission resources.
    m_sites.Reset();
    m_radiance.Reset();
    ReleaseScratch();
}

void ResidentProbeCache::ReleaseScratch()
{
    m_workList.Reset();
    m_tiles.Reset();
    m_planned.Reset();
}

bool ResidentProbeCache::Start(const ResidentProbeTarget& target, RHIResourceInstanceId tlas)
{
    auto basis = m_target;
    basis.power = target.power;
    if (basis == target && m_tlas == tlas && m_sites)
    {
        if (m_target.power != target.power)
        {
            // The field stores the same unexposed 20 cd basis. A new power
            // needs a new accepted presentation, not a new transport solve.
            m_target = target;
            m_candidate.reset();
            m_ready = false;
        }
        return true;
    }

    Invalidate();
    // Populate one immutable upload buffer on key changes only. No per-slice
    // masks, tile results or adaptive work lists cross the CPU boundary.
    std::array<Word, RVX_SITES + 1> ordered{};
    ordered[0] = {target.lightPosition[0], target.lightPosition[1],
                  target.lightPosition[2], RVX_REFERENCE_POWER};
    uint32 anchor = 1, remainder = RVX_ANCHORS + 1;
    for (uint32 i = 0; i < RVX_SITES; ++i)
    {
        auto site = m_positions[i];
        if (!std::isfinite(site[0]) || !std::isfinite(site[1]) || !std::isfinite(site[2]))
            return false;
        site[3] = static_cast<float32>(i);
        const uint32 x = (i / RVX_SIDE) % 4;
        const uint32 z = (i % RVX_SIDE) % 4;
        const bool witness = x == z && (x == 0 || x == 2);
        ordered[witness ? anchor++ : remainder++] = site;
    }
    auto desc = Describe(RVX_SITES + 1, "ProbeSites");
    desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
    desc.memoryType = RHIMemoryType::Upload;
    auto sites = m_device.CreateBuffer(desc);
    auto field = Describe(RVX_SITES, "ProbeRadiance");
    field.usage = field.usage | RHIBufferUsage::CopySrc;
    auto radiance = m_device.CreateBuffer(field);
    auto planned = m_device.CreateBuffer(Describe(RVX_SLICE + 1, "ProbeSlice"));
    auto tiles = m_device.CreateBuffer(Describe(RVX_SLICE * RVX_TILES_PER_SITE, "ProbeTiles"));
    if (!sites || !radiance || !planned || !tiles)
        return false;
    void* mapped = sites->Map();
    if (!mapped)
        return false;
    std::memcpy(mapped, ordered.data(), sizeof(ordered));
    if (!sites->CommitMappedWrite())
        return false;
    m_sites = std::move(sites);
    m_radiance = std::move(radiance);
    m_planned = std::move(planned);
    m_tiles = std::move(tiles);
    m_target = target;
    m_tlas = tlas;
    return true;
}

std::optional<ResidentProbeCache::Recording> ResidentProbeCache::Record(
    RenderGraph& graph, uint64 sequence, const ResidentProbeTarget& target,
    const ResidentProbeScene& scene, float32 staticFallback)
{
    if (m_recording || sequence <= m_lastSequence ||
        graph.GetQueueExecutionMode() != RenderGraph::QueueExecutionMode::GraphicsOnly)
        return std::nullopt;
    if (!Valid(target) || !std::isfinite(staticFallback) || staticFallback < 0 ||
        !scene.tlas || !scene.tlas->GetResourceInstanceId().IsValid() ||
        !m_kernels.computePipelineLayout || !m_kernels.tracePipelineLayout ||
        !m_kernels.plan || !m_kernels.reduce || !m_kernels.resolve || !m_kernels.computeLayout ||
        (m_schedule != Schedule::Fixed && (!m_kernels.compact || !m_kernels.scatter)) ||
        !m_kernels.trace || !m_kernels.table || !m_kernels.traceLayout ||
        m_tracker.GetTopology().completionMode != RHIQueueCompletionMode::NativeTimeline ||
        !Poll() || !Start(target, scene.tlas->GetResourceInstanceId()))
    {
        Invalidate();
        return std::nullopt;
    }
    // Graphics ordering makes the list visible to the GPU before its count
    // necessarily reaches the CPU. Allow at most one guarded, non-final batch.
    const bool speculative = m_classifying && !m_speculated && m_schedule == Schedule::Overlap;
    const auto limit = m_scheduled < RVX_ANCHORS ? RVX_ANCHORS : m_limit;
    const uint32 count = m_classifying && !speculative ? 0 : std::min(RVX_SLICE, limit - m_scheduled);
    if (count && (!graph.GetBufferDesc(scene.storage) || scene.bottomLevels.empty()))
        return std::nullopt;

    const bool classify = count && m_schedule != Schedule::Fixed && m_scheduled + count == RVX_ANCHORS;
    const bool packed = count && m_scheduled >= RVX_ANCHORS &&
                        (m_schedule == Schedule::Compact || m_schedule == Schedule::Overlap);
    const bool validate = classify || (count && m_scheduled + count == m_limit);
    if (classify)
    {
        m_workList = m_device.CreateBuffer(Describe(1 + RVX_SITES - RVX_ANCHORS, "ProbeWorkList"));
        if (!m_workList)
            return std::nullopt;
    }
    if (validate)
    {
        RHIBufferDesc desc;
        desc.size = sizeof(float32);
        desc.memoryType = RHIMemoryType::Readback;
        desc.usage = RHIBufferUsage::CopyDst;
        desc.debugName = "ProbeFieldStatus";
        m_status = m_device.CreateBuffer(desc);
        if (!m_status)
            return std::nullopt;
    }

    const Ticket ticket{graph.GetGraphIdentity(), graph.GetRecordingGeneration(), sequence,
                        m_radiance->GetResourceInstanceId()};
    auto receipt = std::make_shared<Receipt>();
    if (!graph.ObserveExecution(receipt))
        return std::nullopt;
    m_recording = Work{ticket, count, graph.GetRecordedPassCount(), std::move(receipt),
                       classify, validate, speculative};
    m_lastSequence = sequence;
    const auto import = [&](const RHIBufferRef& buffer, const char* name, bool fresh = false)
    {
        // A single ordered Graphics timeline and an explicit shader-read exit
        // convention allow the next graph to record before the last retires.
        const auto handle = graph.ImportBuffer(buffer, m_scheduled && !fresh ? RHIResourceState::ShaderResource
                                                                 : RHIResourceState::Common,
                                                {name, RGImportedResourceClass::Persistent});
        graph.SetExportState(handle, RHIResourceState::ShaderResource);
        return handle;
    };
    // Validated unit-scale data already has the consumer layout. Only
    // expose it for reading, with a fresh handle on every graph.
    if (m_ready && target.power == RVX_REFERENCE_POWER)
        return Recording{ticket, import(m_radiance, "ProbeRadiance"), m_scheduled, 0, true, true};

    const auto sites = graph.ImportBuffer(m_sites, RHIResourceState::ShaderResource,
                                          {"ProbeSites", RGImportedResourceClass::Persistent});
    RGBufferHandle workList;
    if (classify || packed)
        workList = import(m_workList, "ProbeWorkList", classify);
    RGBufferHandle field;
    if (count || m_ready)
        field = import(m_radiance, "ProbeRadiance");
    if (count)
    {
        const ResidentProbeSlice slice{sites, field, import(m_planned, "ProbeSlice"),
                                       import(m_tiles, "ProbeTiles"), m_scheduled, count,
                                       workList, packed, classify, speculative};
        RecordResidentProbeUpdate(graph, m_device, m_kernels, scene, slice);
    }
    auto resolved = Describe(RVX_SITES + (validate ? 1u : 0u), "ProbeResolved");
    resolved.usage = resolved.usage | RHIBufferUsage::CopySrc;
    const auto output = graph.CreateBuffer(resolved);
    RecordResidentProbeResolve(graph, m_device, m_kernels, sites, field, output, m_ready, validate,
                               target.power / RVX_REFERENCE_POWER, staticFallback,
                               classify ? workList : RGBufferHandle{});
    if (validate)
    {
        // Classification and final validation each write one status word.
        // It never exposes the candidate before the presentation gate.
        const auto status = graph.ImportBuffer(m_status, RHIResourceState::CopyDest);
        graph.SetExportState(status, RHIResourceState::CopyDest);
        struct Check { RGBufferHandle source, target; };
        graph.AddPass<Check>("ProbeStatus", RenderGraphPassType::Copy,
            [output, status](RenderGraphBuilder& builder, Check& data)
            {
                data.source = builder.Read(output, RHIResourceState::CopySource);
                data.target = builder.Write(status, RHIResourceState::CopyDest);
            },
            [](const Check& data, RenderGraphPassContext& pass)
            {
                auto* source = pass.GetBuffer(data.source);
                auto* target = pass.GetBuffer(data.target);
                if (!source || !target)
                {
                    pass.MarkExecutionFailed("Probe status copy unavailable");
                    return;
                }
                pass.Commands().CopyBuffer(source, target, sizeof(Grid), 0, sizeof(float32));
            });
    }
    return Recording{ticket, output, m_scheduled, count, m_ready, false, classify, validate, speculative};
}

bool ResidentProbeCache::Recorded(const RenderGraph& graph, Ticket ticket) const
{
    if (!m_recording || ticket != m_recording->ticket ||
        graph.GetGraphIdentity() != ticket.graph || graph.GetRecordingGeneration() != ticket.generation ||
        !graph.GetCompileStats().compileValid || graph.GetCompileStats().finalQueuePolicy != RGQueuePolicy::GraphicsOnly)
        return false;
    if (m_ready && m_target.power == RVX_REFERENCE_POWER)
        return true; // No producer passes. Submission still requires the exact graph receipt.
    size_t index = m_recording->passOffset;
    auto next = [&](const char* name) { return graph.DidPassSucceed(index++, name); };
    if (m_recording->count && (!next("ProbePlan") || !next("ProbeTrace") || !next("ProbeReduce")))
        return false;
    if (m_recording->classification && (!next("ProbeCompact") || !next("ProbeScatter")))
        return false;
    return next("ProbeResolve") && (!m_recording->validation || next("ProbeStatus"));
}

bool ResidentProbeCache::Submitted(const RenderGraph& graph, Ticket ticket, GPUCompletionPoint point)
{
    if (!m_recording || ticket != m_recording->ticket)
        return false;
    if (point.domain != GPUQueueDomain::Graphics || !point.value || point != m_recording->receipt->point ||
        point.value != m_tracker.GetLastSubmittedValue(GPUQueueDomain::Graphics) || !Recorded(graph, ticket))
    {
        Invalidate();
        return false;
    }
    if (m_recording->speculative)
        m_speculated = true;
    else
        m_scheduled += m_recording->count;
    if (m_recording->validation)
    {
        m_statusPoint = point;
        m_classifying = m_recording->classification;
        if (!m_classifying)
            ReleaseScratch(); // Submitted graph retains imports until GPU retirement.
    }
    m_recording.reset();
    // A classification submission can also be the final submission.
    // Its presentation is provisional until its exact result is known.
    if ((m_classifying || m_scheduled == m_limit) && !m_ready && !m_candidate)
        m_candidate = Candidate{ticket, point, false};
    return true;
}

bool ResidentProbeCache::Cancel(Ticket ticket)
{
    if (!m_recording || ticket != m_recording->ticket)
        return false;
    // A cancelled definition can still own an execution. Do not let a
    // delayed submission write into the replacement field.
    Invalidate();
    return true;
}

bool ResidentProbeCache::Presented(Ticket ticket, RHIPresentResult result, bool qualified)
{
    if (!m_candidate || m_candidate->ticket != ticket || m_candidate->presented)
        return false;
    if (!qualified || !IsRHIPresentAccepted(result))
    {
        m_candidate.reset();
        return false;
    }
    m_candidate->presented = true;
    return true;
}

bool ResidentProbeCache::Poll()
{
    if (m_device.QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
    {
        Invalidate();
        return false;
    }
    if (m_statusPoint.value)
    {
        const auto status = m_tracker.Query(m_statusPoint);
        if (status == GPUCompletionStatus::Pending)
            return true;
        if (status != GPUCompletionStatus::Completed)
        {
            Invalidate();
            return false;
        }
        float32 valid = 0;
        if (const auto* bytes = m_status->Map())
        {
            std::memcpy(&valid, bytes, sizeof(valid));
            m_status->Unmap();
        }
        m_statusPoint = {};
        m_status.Reset();
        // 0 is failure. 1 is a fully checked patch. During classification
        // only, 1+N requests N more traces without transferring any indices.
        if (m_classifying && valid >= 1.0f && valid <= 1 + RVX_SITES - RVX_ANCHORS &&
            std::floor(valid) == valid)
        {
            m_classifying = false;
            const auto remaining = static_cast<uint32>(valid) - 1;
            if (remaining)
            {
                m_candidate.reset();
                if (m_schedule == Schedule::Compact || m_schedule == Schedule::Overlap)
                {
                    m_limit = RVX_ANCHORS + remaining;
                    // The same strict test is used by both GPU kernels. Never
                    // allow a speculative slice to own the final validation.
                    if (m_speculated && remaining > RVX_SLICE)
                        m_scheduled += RVX_SLICE;
                }
                else
                    m_workList.Reset(); // Early-exit control falls back to the ordered grid.
                return true;
            }
            m_limit = RVX_ANCHORS;
            ReleaseScratch();
        }
        if (valid != 1.0f)
        {
            Invalidate();
            return true; // Retry from fresh storage on the next recording.
        }
    }
    if (!m_candidate)
        return true;
    switch (m_tracker.Query(m_candidate->completion))
    {
    case GPUCompletionStatus::Pending:
        return true;
    case GPUCompletionStatus::Completed:
        if (m_candidate->presented)
        {
            m_ready = true;
            m_candidate.reset();
        }
        return true;
    default:
        Invalidate();
        return false;
    }
}
}
