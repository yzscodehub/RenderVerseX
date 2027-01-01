#pragma once

#include "Core/Hash/SHA256.h"
#include "Core/Log.h"
#include "RHI/RHIBuffer.h"
#include "RHI/RHICommandContext.h"
#include "RHI/RHIDevice.h"
#include "RayTracing/IncidentTrace.h"
#include "RayTracing/PointBounceDiagnostics.h"
#include "RayTracing/SceneGICounters.h"
#include "RayTracing/SceneGIReplayInspection.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"

#include <array>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <vector>

namespace RVX::SceneGIReplay
{
    inline constexpr size_t RVX_SELECTION_COUNT = 4;
    using SelectionImages = std::array<RGTextureHandle, RVX_SELECTION_COUNT>;

    // Color captures with mask auditing observe the primary trace and its
    // inputs. Dual evaluation observes four additional traces instead.
    class Capture final
    {
        static constexpr uint32 RVX_COUNTER_BYTES = 128;
        struct Plane
        {
            uint32 width = 0, height = 0, pitch = 0, pixelBytes = 0;
            RGTextureHandle image{};
            RGBufferHandle target{};
            RHIBufferRef readback;

            bool Allocate(IRHIDevice& device, RenderFeatureGraphBuilder& graph, RGTextureHandle input,
                          RHIFormat format = RHIFormat::RGBA16_FLOAT)
            {
                const auto* desc = graph.GetGraph().GetTextureDesc(input);
                if (!desc || !desc->width || !desc->height || desc->format != format ||
                    desc->sampleCount != RHISampleCount::Count1 || desc->mipLevels != 1 || desc->arraySize != 1 ||
                    !HasFlag(desc->usage, RHITextureUsage::CopySrc))
                    return false;
                image = input;
                width = desc->width;
                height = desc->height;
                switch (format)
                {
                    case RHIFormat::RGBA16_FLOAT: pixelBytes = 8u; break;
                    case RHIFormat::D32_FLOAT:
                    case RHIFormat::RGBA8_UNORM:
                    case RHIFormat::R32_UINT: pixelBytes = 4u; break;
                    default: return false;
                }
                const uint64 rowBytes = (uint64{width} * pixelBytes + 255u) & ~uint64{255u};
                if (rowBytes > (std::numeric_limits<uint32>::max)()) return false;
                pitch = static_cast<uint32>(rowBytes);
                RHIBufferDesc buffer;
                buffer.size = rowBytes * height;
                buffer.usage = RHIBufferUsage::CopyDst;
                buffer.memoryType = RHIMemoryType::Readback;
                buffer.debugName = "SceneGIReplayPixels";
                readback = device.CreateBuffer(buffer);
                if (!readback || readback->GetSize() != buffer.size) return false;
                target = graph.ImportBuffer(readback, RHIResourceState::CopyDest);
                if (!target.IsValid()) return false;
                graph.SetExportState(target, RHIResourceState::CopyDest);
                return true;
            }

            void DeclareCopy(RenderGraphBuilder& builder)
            {
                image = builder.Read(image, RHIResourceState::CopySource);
                target = builder.Write(target, RHIResourceState::CopyDest);
            }

            bool Copy(RenderGraphPassContext& ctx) const
            {
                RHITexture* source = ctx.GetTexture(image);
                RHIBuffer* dest = ctx.GetBuffer(target);
                if (!source || !dest || dest != readback.Get() ||
                    !ctx.RetainSubmissionResource(Ref<RefCounted>(readback)))
                    return false;
                RHIBufferTextureCopyDesc copy;
                copy.bufferRowPitch = pitch;
                copy.bufferImageHeight = height;
                copy.textureRegion = {0, 0, width, height};
                ctx.Commands().CopyTextureToBuffer(source, dest, copy);
                return true;
            }
        };

        struct Trial
        {
            uint32 flags = 0;
            RHIBufferRef counter;
            RHIBufferRef readback;
            RGBufferHandle counterHandle{}, readbackHandle{};
            Ref<IncidentTrace> trace;
            Plane plane;
        };

        struct Mapping final
        {
            explicit Mapping(RHIBuffer& input) : buffer(input), data(static_cast<const uint8*>(input.Map())) {}
            ~Mapping() { if (data) buffer.Unmap(); }
            Mapping(const Mapping&) = delete;
            Mapping& operator=(const Mapping&) = delete;
            RHIBuffer& buffer;
            const uint8* data;
        };

    public:
        // A single prefilter image needs the same copy and row validation
        // as the replay controls, without allocating or tracing extra arms.
        class Irradiance final
        {
        public:
            bool Allocate(IRHIDevice& device, RenderFeatureGraphBuilder& graph, RGTextureHandle resolved)
            {
                return m_plane.Allocate(device, graph, resolved);
            }

            void DeclareCopy(RenderGraphBuilder& builder) { m_plane.DeclareCopy(builder); }
            bool Copy(RenderGraphPassContext& ctx) const { return m_plane.Copy(ctx); }

            bool Inspect(uint32 receivers, std::string& digest) const
            {
                return Inspect(receivers, digest, [](const uint8*, uint64, uint32, uint32, uint32) { return true; });
            }

            // Run the diagnostic while the original post-gather readback is
            // mapped. The visitor receives no GPU object or mutable storage.
            template<class InspectPixels>
            bool Inspect(uint32 receivers, std::string& digest, InspectPixels inspectPixels) const
            {
                if (!m_plane.readback) return false;
                Mapping pixels(*m_plane.readback.Get());
                const uint64 bytes = m_plane.readback->GetSize();
                PlaneSummary summary;
                if (!InspectPlane(pixels.data, bytes, pixels.data, bytes, m_plane.width,
                                  m_plane.height, m_plane.pitch, summary) ||
                    summary.traced != receivers || summary.shared ||
                    !inspectPixels(pixels.data, bytes, m_plane.width, m_plane.height, m_plane.pitch))
                    return false;
                digest = std::move(summary.sha256);
                return true;
            }

        private:
            Plane m_plane;
        };

        // The real primary output is retained as the independent dual-evaluation
        // reference. All four controls have independent UAVs and immutable CBs.
        template<class UploadConstants>
        bool Prepare(IRHIDevice& device, RenderFeatureGraphBuilder& graph, const IncidentDispatch& primary,
                     const std::array<uint8, 256>& constants, uint64 request, uint64 tick, uint32 seed,
                     const RenderSceneGISamplingSettings& settings,
                     const std::array<RGTextureHandle, 4>& visible, UploadConstants&& uploadConstants)
        try
        {
            if (!request || !m_primary.Allocate(device, graph, primary.output)) return false;
            m_request = request;
            m_tick = tick;
            m_seed = seed;
            m_inputs = Hash::FormatSHA256Digest(Hash::ComputeSHA256(constants.data(), 112u));
            if (!settings.compareOpacity)
            {
                constexpr std::array formats{RHIFormat::D32_FLOAT, RHIFormat::RGBA8_UNORM,
                                             RHIFormat::R32_UINT, RHIFormat::RGBA16_FLOAT};
                for (size_t i = 0; i < m_surfaces.size(); ++i)
                {
                    auto& plane = m_surfaces[i];
                    if (!plane.Allocate(device, graph, visible[i], formats[i]) ||
                        plane.width != m_primary.width || plane.height != m_primary.height)
                        return false;
                }
                return true;
            }
            const auto outputDesc = *graph.GetGraph().GetTextureDesc(primary.output);
            using Config = RenderSceneGISamplingSettings;
            constexpr std::array<bool, 4> opacityOnly{false, true, true, false};
            m_trials.resize(opacityOnly.size());
            for (size_t i = 0; i < m_trials.size(); ++i)
            {
                auto& trial = m_trials[i];
                auto control = primary;
                trial.flags = Config::RVX_AUDIT_MASKS | (settings.shareReceivers ? Config::RVX_SHARE_RECEIVERS : 0u) |
                              (opacityOnly[i] ? Config::RVX_OPACITY_ONLY : 0u);
                auto bytes = constants;
                std::memcpy(bytes.data() + 180u, &trial.flags, sizeof(trial.flags));
                control.constants = uploadConstants(bytes);
                RHIBufferDesc desc;
                desc.size = RVX_COUNTER_BYTES;
                desc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopyDst | RHIBufferUsage::CopySrc;
                desc.debugName = "SceneGIReplayCounters";
                trial.counter = device.CreateBuffer(desc);
                desc.memoryType = RHIMemoryType::Readback;
                desc.usage = RHIBufferUsage::CopyDst;
                desc.debugName = "SceneGIReplayCounterReadback";
                trial.readback = device.CreateBuffer(desc);
                if (!trial.counter || !trial.readback || !control.constants ||
                    trial.readback->GetSize() < RVX_COUNTER_BYTES) return false;
                trial.counterHandle = graph.ImportBuffer(trial.counter, RHIResourceState::Common);
                trial.readbackHandle = graph.ImportBuffer(trial.readback, RHIResourceState::CopyDest);
                if (!trial.counterHandle.IsValid() || !trial.readbackHandle.IsValid()) return false;
                graph.SetExportState(trial.readbackHandle, RHIResourceState::CopyDest);
                control.counters = trial.counter;
                control.counterHandle = trial.counterHandle;
                control.constantHandle = graph.ImportBuffer(control.constants, RHIResourceState::ConstantBuffer);
                control.output = graph.CreateTexture(outputDesc, RenderWorkClass::Lighting);
                if (!control.constantHandle.IsValid() || !control.output.IsValid() ||
                    !trial.plane.Allocate(device, graph, control.output)) return false;
                trial.trace = MakeRef<IncidentTrace>(control);
            }
            return true;
        }
        catch (const std::bad_alloc&)
        {
            return false;
        }

        // Same descriptors except for independent write targets. Keep the
        // constant bytes that were supplied to this single classifier pass.
        bool PrepareSelections(IRHIDevice& device, RenderFeatureGraphBuilder& graph,
                               const RHITextureDesc& desc, const std::array<uint8, 256>& constants,
                               SelectionImages& images)
        try
        {
            if (!images[0].IsValid() || !m_trials.empty() || !m_selectionConstants.empty()) return false;
            m_selectionConstants = Hash::FormatSHA256Digest(Hash::ComputeSHA256(constants.data(), constants.size()));
            for (size_t i = 1; i < images.size(); ++i)
            {
                images[i] = graph.CreateTexture(desc, RenderWorkClass::Lighting);
                if (!images[i].IsValid() || !m_selections[i - 1].Allocate(device, graph, images[i]))
                    return false;
            }
            return true;
        }
        catch (const std::bad_alloc&)
        {
            return false;
        }

        bool AttachPlan(IRHIDevice& device, RenderFeatureGraphBuilder& graph, RGTextureHandle plan)
        {
            return m_plan.Allocate(device, graph, plan);
        }

        void DeclareClear(RenderGraphBuilder& builder) const
        {
            for (const auto& trial : m_trials)
                builder.Write(trial.counterHandle, RHIResourceState::CopyDest);
        }

        void Clear(RenderGraphPassContext& ctx, RHIBuffer* zero) const
        {
            for (const auto& trial : m_trials)
                ctx.Commands().CopyBuffer(zero, trial.counter.Get(), 0, 0, RVX_COUNTER_BYTES);
        }

        void Declare(RenderGraphBuilder& builder, const IncidentScene& scene)
        {
            for (auto& trial : m_trials)
                trial.trace->Declare(builder, scene);
        }

        bool Execute(RenderGraphPassContext& ctx, const IncidentScene& scene, IRHIDevice& device, uint64 sequence)
        {
            for (const auto& trial : m_trials)
                if (!trial.trace->Execute(ctx, scene, device, sequence)) return false;
            return true;
        }

        void DeclareCopy(RenderGraphBuilder& builder)
        {
            m_primary.DeclareCopy(builder);
            if (m_plan.readback) m_plan.DeclareCopy(builder);
            if (!m_selectionConstants.empty())
                for (auto& plane : m_selections)
                    plane.DeclareCopy(builder);
            if (m_trials.empty())
                for (auto& plane : m_surfaces)
                    plane.DeclareCopy(builder);
            for (auto& trial : m_trials)
            {
                trial.plane.DeclareCopy(builder);
                builder.Read(trial.counterHandle, RHIResourceState::CopySource);
                builder.Write(trial.readbackHandle, RHIResourceState::CopyDest);
            }
        }

        bool Copy(RenderGraphPassContext& ctx) const
        {
            if (!m_primary.Copy(ctx) || (m_plan.readback && !m_plan.Copy(ctx))) return false;
            if (!m_selectionConstants.empty())
                for (const auto& plane : m_selections)
                    if (!plane.Copy(ctx)) return false;
            if (m_trials.empty())
                for (const auto& plane : m_surfaces)
                    if (!plane.Copy(ctx)) return false;
            for (const auto& trial : m_trials)
            {
                if (ctx.GetBuffer(trial.counterHandle) != trial.counter.Get() ||
                    ctx.GetBuffer(trial.readbackHandle) != trial.readback.Get() ||
                    !ctx.RetainSubmissionResource(Ref<RefCounted>(trial.readback)) ||
                    !trial.plane.Copy(ctx)) return false;
                ctx.Commands().CopyBuffer(trial.counter.Get(), trial.readback.Get(), 0, 0, RVX_COUNTER_BYTES);
            }
            return true;
        }

        // Inspect only after the submitting fence and the exact presentation.
        // Equality is evaluated separately from whether each observation was
        // valid: retain mismatches so the complete three-frame window survives.
        bool Inspect(uint64 sequence, const RenderSceneGIStats& primary,
                     const PointBounce::Counters& primaryCounts) const
        try
        {
            if (!primary.sampling || !m_request) return false;
            const auto& config = *primary.sampling;
            const bool compare = (config.flags & RenderSceneGISamplingSettings::RVX_COMPARE_OPACITY) != 0u;
            if (m_trials.size() != (compare ? 4u : 0u)) return false;
            std::string planHash = "none";
            if (m_plan.readback)
            {
                Mapping plan(*m_plan.readback.Get());
                if (m_plan.width != (m_primary.width + 3u) / 4u ||
                    m_plan.height != (m_primary.height + 3u) / 4u ||
                    !InspectPlan(plan.data, m_plan.readback->GetSize(), m_primary.width, m_primary.height,
                                 m_plan.pitch, m_seed, config.sharedReceivers, planHash))
                    return false;
                if (!compare && !InspectSelections(sequence, config, plan.data, planHash))
                    return false;
            }
            if (static_cast<bool>(m_plan.readback) !=
                static_cast<bool>(config.flags & RenderSceneGISamplingSettings::RVX_SHARE_RECEIVERS))
                return false;
            Mapping reference(*m_primary.readback.Get());
            const uint64 size = m_primary.readback->GetSize();
            if (!reference.data) return false;
            for (size_t slot = 0; slot <= m_trials.size(); ++slot)
            {
                PointBounce::Counters values{};
                uint32 flags = config.flags;
                PlaneSummary summary;
                if (slot == 0)
                {
                    values = primaryCounts;
                    if (!InspectPlane(reference.data, size, reference.data, size, m_primary.width,
                                      m_primary.height, m_primary.pitch, summary)) return false;
                }
                else
                {
                    const auto& trial = m_trials[slot-1];
                    flags = trial.flags;
                    Mapping counters(*trial.readback.Get());
                    if (!counters.data) return false;
                    std::memcpy(values.data(), counters.data, RVX_COUNTER_BYTES);
                    const auto& plane = trial.plane;
                    Mapping pixels(*plane.readback.Get());
                    if (!InspectPlane(pixels.data, plane.readback->GetSize(), reference.data, size,
                                      plane.width, plane.height, plane.pitch, summary)) return false;
                }

                auto work = primary;
                work.receivers = values[8];
                work.lightEvaluations = values[21];
                work.shadowRays = values[15];
                work.shadowVisible = values[16];
                work.shadowTruncated = values[17];
                work.sampling = RenderSceneGISamplingStats{config.version, flags, config.samples,
                    config.segmentLimit, values[27], values[28], values[29], values[30], values[31]};
                const uint32 packed = config.segmentLimit | (flags << 8u) | (config.version << 16u);
                if (values[1] || values[4] || values[10] || values[12] != SceneGILights::RVX_TAG ||
                    values[13] != static_cast<uint32>(sequence) || values[14] != static_cast<uint32>(sequence >> 32u) ||
                    values[18] != work.directionalCount || values[19] != work.pointCount || values[20] != work.spotCount ||
                    values[22] > config.segmentLimit || values[23] > config.segmentLimit || values[24] ||
                    values[25] != packed || values[27] != summary.traced || values[28] != summary.shared ||
                    uint64{values[3]} + values[21] > values[2] ||
                    !SceneGICounters::Consistent(work, values[0], values[2], values[10],
                                                 config.samples, config.segmentLimit))
                    return false;
                if (!compare)
                    return InspectInputs(sequence, config, values, planHash, summary);
                RVX_RENDER_INFO(
                    "RVX_SCENE_GI_REPLAY frame={} request={} tick={} slot={} flags={} width={} height={} "
                    "seed={} inputs={} plan={} raw={} traced={} shared={} rays={} hits={} transmission={} "
                    "evaluations={} shadows={} visible={} candidates={} fast={} ignored={} different={} first={}",
                    sequence, m_request, m_tick, slot, flags, m_primary.width, m_primary.height, m_seed,
                    m_inputs, planHash, summary.sha256, values[27], values[28], values[0], values[2], values[3],
                    values[21], values[15], values[16], values[29], values[30], values[31],
                    summary.differentPixels, summary.firstDifference);
            }
            return true;
        }
        catch (const std::bad_alloc&)
        {
            return false;
        }

    private:
        bool InspectSelections(uint64 sequence, const RenderSceneGISamplingStats& config,
                               const uint8* reference, const std::string& planHash) const
        {
            if (m_selectionConstants.empty()) return false;
            for (size_t slot = 0; slot < RVX_SELECTION_COUNT; ++slot)
            {
                const Plane& plane = slot ? m_selections[slot - 1] : m_plan;
                if (!plane.readback || plane.width != m_plan.width || plane.height != m_plan.height)
                    return false;
                PlanChanges changes;
                std::string digest = planHash;
                uint32 shared = config.sharedReceivers;
                if (slot)
                {
                    Mapping copy(*plane.readback.Get());
                    const uint64 bytes = plane.readback->GetSize();
                    if (!ComparePlanMasks(reference, m_plan.readback->GetSize(), m_plan.pitch, copy.data,
                                          bytes, plane.pitch, plane.width, plane.height, changes) ||
                        changes.lost > shared || uint64{shared - changes.lost} + changes.gained > 0xffffffffu)
                        return false;
                    shared = shared - changes.lost + changes.gained;
                    if (!InspectPlan(copy.data, bytes, m_primary.width, m_primary.height, plane.pitch,
                                     m_seed, shared, digest)) return false;
                }
                RVX_RENDER_INFO(
                    "RVX_SCENE_GI_SELECTION frame={} request={} tick={} slot={} flags={} seed={} "
                    "constants={} plan={} shared={} gained={} lost={} first={} target={}",
                    sequence, m_request, m_tick, slot, config.flags, m_seed, m_selectionConstants, digest,
                    shared, changes.gained, changes.lost, changes.first, uint64{plane.image.index} + 1u);
            }
            return true;
        }

        bool InspectInputs(uint64 sequence, const RenderSceneGISamplingStats& config,
                           const PointBounce::Counters& values, const std::string& planHash,
                           const PlaneSummary& summary) const
        {
            std::array<std::string, 4> hashes;
            std::string partition;
            for (size_t i = 0; i < m_surfaces.size(); ++i)
            {
                const auto& plane = m_surfaces[i];
                if (!plane.readback) return false;
                Mapping pixels(*plane.readback.Get());
                const uint64 bytes = plane.readback->GetSize();
                if (!HashAttachment(pixels.data, bytes, plane.width, plane.height, plane.pitch,
                                    plane.pixelBytes, hashes[i])) return false;
                // The same visible material can occupy a different runtime slot
                // in two processes. Preserve the physical and partition hashes.
                if (i == 2u)
                {
                    const auto& response = m_surfaces[3];
                    if (!response.readback) return false;
                    Mapping receivers(*response.readback.Get());
                    if (!HashMaterialPartition(pixels.data, bytes, plane.width, plane.height,
                                               plane.pitch, receivers.data, response.readback->GetSize(),
                                               response.pitch, partition)) return false;
                }
            }
            RVX_RENDER_INFO(
                "RVX_SCENE_GI_INPUTS frame={} request={} tick={} flags={} width={} height={} "
                "seed={} inputs={} depth={} normal={} material={} partition={} response={} plan={} "
                "raw={} traced={} shared={} rays={} hits={}",
                sequence, m_request, m_tick, config.flags, m_primary.width, m_primary.height, m_seed,
                m_inputs, hashes[0], hashes[1], hashes[2], partition, hashes[3], planHash, summary.sha256,
                summary.traced, summary.shared, values[0], values[2]);
            return true;
        }

        uint64 m_request = 0;
        uint64 m_tick = 0;
        uint32 m_seed = 0;
        std::string m_inputs;
        Plane m_primary;
        Plane m_plan;
        std::string m_selectionConstants;
        std::array<Plane, RVX_SELECTION_COUNT - 1u> m_selections{};
        std::array<Plane, 4> m_surfaces{};
        std::vector<Trial> m_trials;
    };
}
