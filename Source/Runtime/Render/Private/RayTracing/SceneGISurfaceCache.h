#pragma once

#include "RayTracing/SceneGICaptureRequest.h"
#include "RayTracing/SceneGIReplay.h"
#include "RayTracing/SceneGISurfaceIdentity.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <new>
#include <utility>

namespace RVX::SceneGISurface
{
    inline constexpr uint32 RVX_HEADER = 128u;
    using Mode = RenderSceneGICacheMode;

    // The two experiments share the fence and presentation protocol.
    // Their table formats, identities and sampling semantics are disjoint.
    struct TableLayout
    {
        uint32 tag = 0;
        uint32 capacity = 0;
        uint32 stride = 0;
        [[nodiscard]] constexpr uint32 Bytes() const noexcept { return RVX_HEADER + capacity * stride; }
    };
    inline constexpr TableLayout RVX_TRIANGLES{0x53464331u, 65536u, 48u};
    inline constexpr TableLayout RVX_RADIANCE{0x52444331u, 131072u, 32u};

    // All graph handles die with this recording. The cache publishes only a
    // physical buffer, never an SRV or a handle from another graph.
    struct Recording
    {
        Mode mode = Mode::Disabled;
        bool radiance = false;
        [[nodiscard]] TableLayout Layout() const noexcept { return radiance ? RVX_RADIANCE : RVX_TRIANGLES; }
        uint64 sequence = 0, generation = 0, previous = 0;
        uint64 request = 0, tick = 0;
        bool presentationResolved = false;
        RHIBufferRef source;
        RHIBufferRef table;
        RHIBufferRef zero;
        RHIBufferRef header;
        RGBufferHandle sourceHandle{}, tableHandle{}, zeroHandle{}, headerHandle{};
        SceneGIReplay::Capture::Irradiance observation;

        [[nodiscard]] std::array<uint32, 8> Constants() const noexcept
        {
            const auto layout = Layout();
            return {layout.tag, static_cast<uint32>(mode), layout.capacity, layout.stride,
                    static_cast<uint32>(generation), static_cast<uint32>(generation >> 32u),
                    static_cast<uint32>(previous), static_cast<uint32>(previous >> 32u)};
        }

        void DeclareClear(RenderGraphBuilder& builder) const
        {
            builder.Read(zeroHandle, RHIResourceState::CopySource);
            builder.Write(tableHandle, RHIResourceState::CopyDest);
        }

        [[nodiscard]] bool Clear(RenderGraphPassContext& ctx) const
        {
            if (ctx.GetBuffer(zeroHandle) != zero.Get() || ctx.GetBuffer(tableHandle) != table.Get() ||
                !ctx.RetainSubmissionResource(Ref<RefCounted>(zero)) ||
                !ctx.RetainSubmissionResource(Ref<RefCounted>(table)))
                return false;
            ctx.Commands().CopyBuffer(zero.Get(), table.Get(), 0, 0, Layout().Bytes());
            return true;
        }

        void DeclareTrace(RenderGraphBuilder& builder) const
        {
            constexpr auto stage = RHIShaderStage::AllRayTracing;
            builder.Read(sourceHandle, RHIResourceState::ShaderResource, stage);
            builder.ReadWrite(tableHandle, MakeRGAccessDesc(RHIResourceState::UnorderedAccess, stage));
        }

        [[nodiscard]] bool Bind(RenderGraphPassContext& ctx, RHIDescriptorSetDesc& desc, uint64 frame,
                                const RHIBuffer* counters) const
        {
            if (sequence != frame || !generation || !source || !table || !desc.layout ||
                source == table || source.Get() == counters || table.Get() == counters ||
                source->GetSize() != (previous ? Layout().Bytes() : RVX_HEADER) ||
                table->GetSize() != Layout().Bytes() ||
                !HasFlag(source->GetUsage(), RHIBufferUsage::ShaderResource) ||
                !HasFlag(table->GetUsage(), RHIBufferUsage::UnorderedAccess) ||
                ctx.GetBuffer(sourceHandle) != source.Get() || ctx.GetBuffer(tableHandle) != table.Get())
                return false;
            const auto& entries = desc.layout->GetEntries();
            const auto has = [&](uint32 binding, RHIBindingType type)
            {
                return std::count_if(entries.begin(), entries.end(), [&](const auto& item)
                {
                    return item.binding == binding && item.type == type && item.count == 1u && !item.isDynamic;
                }) == 1;
            };
            if (entries.size() != 20u || !has(18u, RHIBindingType::ShaderResourceBuffer) ||
                !has(19u, RHIBindingType::StorageBuffer) ||
                !ctx.RetainSubmissionResource(Ref<RefCounted>(source)) ||
                !ctx.RetainSubmissionResource(Ref<RefCounted>(table)))
                return false;
            desc.BindBuffer(18, source.Get(), 0, source->GetSize()).BindBuffer(19, table.Get(), 0, Layout().Bytes());
            return true;
        }

        void DeclareCopy(RenderGraphBuilder& builder)
        {
            builder.Read(tableHandle, RHIResourceState::CopySource);
            builder.Write(headerHandle, RHIResourceState::CopyDest);
            if (request) observation.DeclareCopy(builder);
        }

        [[nodiscard]] bool Copy(RenderGraphPassContext& ctx) const
        {
            if (ctx.GetBuffer(tableHandle) != table.Get() || ctx.GetBuffer(headerHandle) != header.Get() ||
                !ctx.RetainSubmissionResource(Ref<RefCounted>(table)) ||
                !ctx.RetainSubmissionResource(Ref<RefCounted>(header)))
                return false;
            ctx.Commands().CopyBuffer(table.Get(), header.Get(), 0, 0, RVX_HEADER);
            return !request || observation.Copy(ctx);
        }

        [[nodiscard]] bool Decode(RenderSceneGISamplingStats& sampling) const
        {
            if (!presentationResolved || !header || header->GetSize() != RVX_HEADER) return false;
            std::array<uint32, RVX_HEADER / sizeof(uint32)> words{};
            const void* bytes = header->Map();
            if (!bytes) return false;
            std::memcpy(words.data(), bytes, RVX_HEADER);
            header->Unmap();
            const auto wide = [&](size_t i) { return uint64{words[i]} | (uint64{words[i + 1]} << 32u); };
            if (words[0] != Layout().tag || words[1] != static_cast<uint32>(mode) ||
                wide(2) != sequence || wide(4) != generation || wide(6) != previous ||
                std::any_of(words.begin() + (radiance ? 26u : 20u), words.end(), [](uint32 v) { return v != 0; }))
                return false;
            if (radiance)
            {
                RenderSceneGIRadianceStats stats{mode, generation, previous, words[8], words[9],
                    words[10], words[11], words[12], words[13], words[14], words[15], words[16],
                    words[17], words[18], words[19], words[20], words[21], words[22], words[23],
                    words[24], words[25]};
                if (!stats.MatchesFrame(sequence)) return false;
                sampling.radianceCache = stats;
                return true;
            }
            RenderSceneGISurfaceStats stats{mode, generation, previous, words[8], words[9],
                words[10], words[11], words[12], words[13], words[14], words[15], words[16],
                words[17], words[18], words[19]};
            if (!stats.MatchesFrame(sequence)) return false;
            sampling.surfaceCache = stats;
            return true;
        }

        [[nodiscard]] bool Observe(uint32 receivers, uint32 seed) const
        {
            if (!request) return true;
            std::string raw;
            if (!observation.Inspect(receivers, raw)) return false;
            RVX_RENDER_INFO("{} frame={} request={} tick={} seed={} mode={} generation={} previous={} raw={}",
                            radiance ? "RVX_GI_RADIANCE_RESULT" : "RVX_GI_SURFACE_RESULT",
                            sequence, request, tick, seed, GetRenderSceneGICacheModeName(mode), generation, previous, raw);
            return true;
        }
    };

    class Cache
    {
    public:
        [[nodiscard]] bool Prepare(Recording& frame, IRHIDevice& device, RenderFeatureGraphBuilder& graph,
                                   const RenderPassRecordContext& context, const RenderResourceRegistry& registry,
                                   const RayTracingSceneManager& scene, const Ref<SceneGIStaticTables>& tables,
                                   uint64 priorPresented, std::string& error)
        {
            const auto fail = [&](const char* reason)
            {
                Invalidate();
                error = reason;
                return false;
            };
            Signature signature;
            if (!BuildSignature(context, registry, scene, device, signature, error))
            {
                Invalidate();
                return false;
            }
            frame.mode = context.sceneGISampling.CacheMode();
            frame.radiance = context.sceneGISampling.radianceMode != Mode::Disabled;
            if (frame.radiance && !AttachRadianceInputs(signature, context, tables, error))
            {
                Invalidate();
                return false;
            }
            frame.sequence = context.identity.frameSequence;
            frame.request = SceneGIReplay::SurfaceRequest(context, signature.extent.width, signature.extent.height);
            frame.tick = context.effectTime.simulationTick;
            frame.generation = m_timeline.Begin(std::move(signature), frame.sequence, priorPresented);
            if (frame.generation != m_generation)
            {
                m_generation = frame.generation;
                m_published.Reset();
            }
            frame.previous = m_timeline.Readable(frame.sequence);
            const uint32 bytes = frame.Layout().Bytes();
            if (!m_zero || m_zero->GetSize() != bytes)
                m_zero = Zero(device, bytes, RHIBufferUsage::CopySrc, "SceneGICacheClear");
            if (!m_cold) m_cold = Zero(device, RVX_HEADER, RHIBufferUsage::ShaderResource, "SceneGISurfaceCold");
            frame.zero = m_zero;
            frame.source = frame.previous ? m_published : m_cold;

            RHIBufferDesc desc;
            desc.size = bytes;
            desc.usage = RHIBufferUsage::ShaderResource | RHIBufferUsage::UnorderedAccess |
                         RHIBufferUsage::CopyDst | RHIBufferUsage::CopySrc;
            desc.debugName = frame.radiance ? "SceneGIRadianceCapture" : "SceneGISurfaceCapture";
            frame.table = device.CreateBuffer(desc);
            desc.size = RVX_HEADER;
            desc.usage = RHIBufferUsage::CopyDst;
            desc.memoryType = RHIMemoryType::Readback;
            desc.debugName = "SceneGISurfaceHeader";
            frame.header = device.CreateBuffer(desc);
            if (!frame.zero || !frame.source || !frame.table || !frame.header ||
                frame.table->GetSize() != bytes || frame.header->GetSize() != RVX_HEADER ||
                frame.table == frame.source || frame.table == frame.zero || frame.header == frame.source)
                return fail("Scene GI surface buffer allocation failed");

            frame.sourceHandle = graph.ImportBuffer(frame.source, RHIResourceState::ShaderResource);
            frame.tableHandle = graph.ImportBuffer(frame.table, RHIResourceState::Common);
            frame.zeroHandle = graph.ImportBuffer(frame.zero, RHIResourceState::CopySource);
            frame.headerHandle = graph.ImportBuffer(frame.header, RHIResourceState::CopyDest);
            if (!frame.sourceHandle.IsValid() || !frame.tableHandle.IsValid() ||
                !frame.zeroHandle.IsValid() || !frame.headerHandle.IsValid())
                return fail("Scene GI surface graph imports failed");
            graph.SetExportState(frame.headerHandle, RHIResourceState::CopyDest);
            graph.SetExportState(frame.tableHandle, RHIResourceState::ShaderResource);
            return true;
        }

        void Presented(Recording& frame, bool qualified) noexcept
        {
            if (frame.presentationResolved) return;
            frame.presentationResolved = true;
            m_timeline.Presented(frame.generation, frame.sequence, qualified);
            if (!qualified) Reject(frame);
        }

        void Publish(const Recording& frame) noexcept
        {
            if (frame.presentationResolved && m_timeline.Publish(frame.generation, frame.sequence))
                m_published = frame.table;
        }

        void Reject(const Recording& frame) noexcept
        {
            if (frame.generation == m_generation) Invalidate();
        }

        void Invalidate() noexcept
        {
            m_timeline.Invalidate();
            m_published.Reset();
            m_generation = 0;
        }

    private:
        static RHIBufferRef Zero(IRHIDevice& device, uint32 size, RHIBufferUsage usage, const char* name)
        {
            RHIBufferDesc desc;
            desc.size = size;
            desc.usage = usage;
            desc.memoryType = RHIMemoryType::Upload;
            desc.debugName = name;
            auto buffer = device.CreateBuffer(desc);
            if (!buffer || buffer->GetSize() != size) return {};
            auto* bytes = buffer->Map();
            if (!bytes) return {};
            std::memset(bytes, 0, size);
            if (!buffer->CommitMappedWrite()) return {};
            return buffer;
        }

        Timeline m_timeline;
        uint64 m_generation = 0;
        RHIBufferRef m_published;
        RHIBufferRef m_cold;
        RHIBufferRef m_zero;
    };
}
