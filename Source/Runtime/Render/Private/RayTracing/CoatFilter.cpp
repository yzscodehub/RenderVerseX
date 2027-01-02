#include "RayTracing/CoatFilter.h"

#include "Render/Graph/RenderGraphExecution.h"
#include "Resources/RenderSubmissionTracker.h"

#include <atomic>
#include <cstring>

namespace RVX
{
    namespace
    {
        constexpr auto RVX_COAT_STAGE = RHIShaderStage::Compute;
        const auto RVX_COAT_USAGE = RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess;
        constexpr auto RVX_SIGNAL = RHIFormat::RGBA16_FLOAT;
        constexpr auto RVX_SURFACE = RHIFormat::RGBA32_UINT;

        struct Constants
        {
            Mat4 clipToPrevious;
            Vec4 depth;
            Vec4 previousDepth;
            Vec4 previousEyeClip;
            Vec4 inverseFocal;
            std::array<uint32,4> extentPolicy;
            std::array<uint32,4> limits;
        };
        static_assert(sizeof(Constants) == 160 && offsetof(Constants, extentPolicy) == 128);

        RHIBufferRef UploadCoatConstants(IRHIDevice& device, const Constants& constants)
        {
            RHIBufferDesc desc;
            desc.size = 256;
            desc.usage = RHIBufferUsage::Constant;
            desc.memoryType = RHIMemoryType::Upload;
            desc.debugName = "CoatFilterConstants";
            auto buffer = device.CreateBuffer(desc);
            void* data = buffer ? buffer->Map() : nullptr;
            if (!data)
                return {};
            std::memset(data, 0, 256);
            std::memcpy(data, &constants, sizeof(constants));
            return buffer->CommitMappedWrite() ? buffer : RHIBufferRef{};
        }

        bool Validate(const CoatFilterInputs& in, RenderFeatureGraphBuilder& graph)
        {
            const auto& frame = in.frame.identity.previousFrame;
            if (!in.device || !in.pipeline || !in.layout || !in.dependencies.layout ||
                !graph.IsValid() || !in.recording.Matches(graph.GetGraph()) ||
                in.recording.frameSequence != frame.frameSequence || !in.frame.IsValid() ||
                !in.settings.IsValid() || in.frame.policy != in.settings.Key() || !in.materialCount ||
                !(in.inverseFocalLength.x > 0 && std::isfinite(in.inverseFocalLength.x)) ||
                !(in.inverseFocalLength.y > 0 && std::isfinite(in.inverseFocalLength.y)))
                return false;
            const auto extent = in.frame.identity.extent;
            const std::array sources{in.raw, in.depth, in.guide, in.material, in.response,
                                     in.route, in.scene, in.baseline};
            constexpr std::array formats{RVX_SIGNAL, RHIFormat::D32_FLOAT, RVX_SIGNAL, RHIFormat::R32_UINT,
                                         RVX_SIGNAL, RHIFormat::R8_UNORM, RVX_SIGNAL, RVX_SIGNAL};
            for (size_t i = 0; i < sources.size(); ++i)
            {
                const auto h = sources[i];
                if (!h.IsValid() || h.hasSubresourceRange || !HasCurrentGraphProvenance(h, in.recording))
                    return false;
                for (size_t j = 0; j < i; ++j)
                    if (sources[j].index == h.index)
                        return false;
                const auto* desc = graph.GetGraph().GetTextureDesc(h);
                if (!desc || desc->format != formats[i] || desc->width != extent.width ||
                    desc->height != extent.height || desc->dimension != RHITextureDimension::Texture2D ||
                    desc->depth != 1 || desc->arraySize != 1 || desc->sampleCount != RHISampleCount::Count1 ||
                    !HasFlag(desc->usage, RHITextureUsage::ShaderResource))
                    return false;
            }
            const auto accepts = [&](RGBufferHandle h, RHIBufferUsage usage, uint64 minimum)
            {
                if (!h.IsValid() || h.hasRange || !HasCurrentGraphProvenance(h, in.recording))
                    return false;
                const auto* desc = graph.GetGraph().GetBufferDesc(h);
                return desc && desc->size >= minimum && HasFlag(desc->usage, usage);
            };
            return in.exposure.index != in.counters.index &&
                   accepts(in.exposure, RHIBufferUsage::ShaderResource, 48) &&
                   accepts(in.counters, RHIBufferUsage::UnorderedAccess, 256);
        }
    }

    // The graph can outlive the issuing view. Keep only this candidate's
    // submission evidence in the observer, never a pointer to the owner.
    struct CoatFilter::Receipt final : IRenderGraphExecutionTerminalObserver
    {
        std::atomic<bool> recorded{false};
        std::atomic<bool> failed{false};
        std::atomic<uint64> signal{0};

        void OnRenderGraphSubmitted(const GPUCompletionToken& token) noexcept override
        {
            if (token.count != 1 || token.points[0].domain != GPUQueueDomain::Graphics ||
                !token.points[0].value || signal.exchange(token.points[0].value))
                failed = true;
        }
        void OnRenderGraphAborted() noexcept override { failed = true; }
        void OnRenderGraphDeviceLost() noexcept override { failed = true; }
        void OnRenderGraphRetired() noexcept override {}
    };

    struct CoatFilter::Pass
    {
        IRHIDevice* device = nullptr;
        RHIPipelineRef pipeline;
        RHIDescriptorSetLayoutRef layout;
        RayTracingPipelineDependencies dependencies;
        RHIBufferRef constants;
        RGBufferHandle constantHandle{}, exposure{}, counters{};
        std::array<RGTextureViewHandle,10> reads{};
        std::array<RGTextureViewHandle,3> writes{};
        std::shared_ptr<Receipt> receipt;
        std::shared_ptr<IIncidentObserver> observer;
        uint64 sequence = 0;
        RenderOutputExtent size{};
    };

    RHIDescriptorSetLayoutDesc CoatFilter::Layout()
    {
        RHIDescriptorSetLayoutDesc result;
        result.debugName = "CoatFilterLayout";
        result.AddBinding(0, RHIBindingType::UniformBuffer, RVX_COAT_STAGE);
        for (uint32 i = 1; i <= 10; ++i)
            result.AddBinding(i, RHIBindingType::SampledTexture, RVX_COAT_STAGE);
        result.AddBinding(11, RHIBindingType::ShaderResourceBuffer, RVX_COAT_STAGE);
        for (uint32 i = 12; i <= 14; ++i)
            result.AddBinding(i, RHIBindingType::StorageTexture, RVX_COAT_STAGE);
        result.AddBinding(15, RHIBindingType::StorageBuffer, RVX_COAT_STAGE);
        return result;
    }

    bool CoatFilter::EnsureStorage(IRHIDevice& device, RenderOutputExtent size)
    {
        if (m_device == &device && m_size == size)
            return true;
        std::array<Slot,2> storage;
        auto color = RHITextureDesc::Texture2D(size.width, size.height, RVX_SIGNAL, RVX_COAT_USAGE);
        auto surface = RHITextureDesc::Texture2D(size.width, size.height, RVX_SURFACE, RVX_COAT_USAGE);
        color.debugName = "CoatRadianceAndAge";
        surface.debugName = "CoatReceiverAndHit";
        for (auto& slot : storage)
        {
            slot.radiance = device.CreateTexture(color);
            slot.surface = device.CreateTexture(surface);
            if (!slot.radiance || !slot.surface)
                return false;
        }
        m_device = &device;
        m_size = size;
        m_history = std::move(storage);
        m_initialized = false;
        m_prior = {};
        m_read = 0;
        return true;
    }

    bool CoatFilter::Record(RenderFeatureGraphBuilder& graph, const CoatFilterInputs& in,
                            RGTextureHandle& resolved)
    {
        resolved = {};
        if (m_pending || !Validate(in, graph) || !EnsureStorage(*in.device, in.frame.identity.extent))
            return false;

        const auto reprojection = SelectCoatReprojection(
            m_prior, in.frame, m_initialized && in.previousOffered && in.settings.mode >= CoatFilterMode::Temporal,
            in.previousJittered);
        const auto& depth = reprojection.valid ? m_prior.depthProjection : in.frame.depthProjection;
        const Constants cb{
            reprojection.currentToPrevious, in.frame.depthProjection, depth, reprojection.previousEyeClip,
            Vec4(in.inverseFocalLength, 0.0f, 0.0f),
            {m_size.width, m_size.height, static_cast<uint32>(in.settings.mode), reprojection.valid ? 1u : 0u},
            {in.materialCount, in.settings.proposals, static_cast<uint32>(in.recording.frameSequence), in.frame.policy}};
        auto constants = UploadCoatConstants(*in.device, cb);
        if (!constants)
            return false;
        const auto handle = graph.ImportBuffer(constants, RHIResourceState::ConstantBuffer);
        const auto& src = m_history[m_read];
        const auto& dst = m_history[m_read ^ 1u];
        const auto import = [&](const RHITextureRef& t, const char* name)
        {
            // Both slots are exported to the terminal graphics domain with
            // compute SRV access. The slot read this frame is written next.
            const RGImportedResourceMetadata metadata{name, RGImportedResourceClass::History};
            if (!m_initialized)
                return graph.ImportTexture(t, RHIResourceState::Undefined, metadata);
            return graph.ImportTexture(t, MakeRHITextureAccessSnapshot(
                RHIResourceState::ShaderResource, RVX_COAT_STAGE), metadata);
        };
        const std::array reads{in.raw, in.depth, in.guide, in.material, in.response, in.route,
                               in.scene, in.baseline, import(src.radiance, "CoatPreviousColor"),
                               import(src.surface, "CoatPreviousSurface")};
        auto desc = RHITextureDesc::Texture2D(m_size.width, m_size.height, RVX_SIGNAL,
                                               RVX_COAT_USAGE | RHITextureUsage::RenderTarget);
        desc.debugName = "CoatResolvedScene";
        const std::array writes{graph.CreateTexture(desc), import(dst.radiance, "CoatCurrentColor"),
                                import(dst.surface, "CoatCurrentSurface")};
        if (!handle.IsValid() || !reads[8].IsValid() || !reads[9].IsValid() ||
            !writes[0].IsValid() || !writes[1].IsValid() || !writes[2].IsValid())
            return false;

        auto receipt = std::make_shared<Receipt>();
        if (!in.recording.graph->ObserveExecution(receipt))
            return false;
        m_pending = receipt;
        m_recorded = in.frame;
        const bool added = graph.AddPass<Pass>("CoatFilterResolve", RenderGraphPassType::Compute,
            [in, handle, constants, reads, writes, receipt](RenderGraphBuilder& b, Pass& pass)
            {
                pass.device = in.device;
                pass.pipeline = in.pipeline;
                pass.dependencies = in.dependencies;
                pass.layout = in.layout;
                pass.size = in.frame.identity.extent;
                pass.receipt = receipt;
                pass.observer = in.observer;
                pass.sequence = in.recording.frameSequence;
                pass.constants = constants;
                pass.constantHandle = b.Read(handle, RHIResourceState::ConstantBuffer, RVX_COAT_STAGE);
                pass.exposure = b.Read(in.exposure, RHIResourceState::ShaderResource, RVX_COAT_STAGE);
                pass.counters = b.ReadWrite(in.counters, MakeRGAccessDesc(
                    RHIResourceState::UnorderedAccess, RVX_COAT_STAGE));
                for (size_t i = 0; i < reads.size(); ++i)
                {
                    RHITextureViewDesc view;
                    view.type = RHITextureViewType::ShaderResource;
                    view.format = b.GetTextureDesc(reads[i])->format;
                    view.dimension = RHITextureDimension::Texture2D;
                    if (i == 1)
                        view.subresourceRange.aspect = RHITextureAspect::Depth;
                    pass.reads[i] = b.Read(b.CreateTextureView(reads[i], view),
                        MakeRGAccessDesc(RHIResourceState::ShaderResource, RVX_COAT_STAGE));
                }
                for (size_t i = 0; i < writes.size(); ++i)
                {
                    RHITextureViewDesc view;
                    view.type = RHITextureViewType::UnorderedAccess;
                    view.format = i == 2 ? RVX_SURFACE : RVX_SIGNAL;
                    pass.writes[i] = b.Write(b.CreateTextureView(writes[i], view),
                        MakeRGAccessDesc(RHIResourceState::UnorderedAccess, RVX_COAT_STAGE));
                }
                // A read-only slot may have moved to the async compute queue
                // as well. Leaving it there loses ownership at the next
                // import, even though its logical layout remains shader-read.
                const auto boundary = MakeRHIAccessSnapshot(
                    RHIResourceState::ShaderResource, RVX_COAT_STAGE, GPUQueueDomain::Graphics);
                for (auto persistent : {reads[8], reads[9], writes[1], writes[2]})
                    b.SetExportAccess(persistent, boundary);
            }, Execute);
        if (!added)
        {
            Abandon();
            return false;
        }
        resolved = writes[0];
        return true;
    }

    void CoatFilter::Execute(const Pass& p, RenderGraphPassContext& c)
    {
        auto* exposure = c.GetBuffer(p.exposure);
        auto* counters = c.GetBuffer(p.counters);
        if (!exposure || !counters || c.GetBuffer(p.constantHandle) != p.constants.Get())
        {
            c.MarkExecutionFailed("Coat filter buffers missing or stale");
            return;
        }
        RHIDescriptorSetDesc desc;
        desc.layout = p.layout.Get();
        desc.debugName = "CoatFilterBindings";
        desc.BindBuffer(0, p.constants.Get(), 0, 256).BindBuffer(11, exposure).BindBuffer(15, counters);
        for (uint32 i = 0; i < 13; ++i)
        {
            auto* view = c.GetTextureView(i < 10 ? p.reads[i] : p.writes[i - 10]);
            if (!view)
            {
                c.MarkExecutionFailed("Missing coat filter SRV or UAV");
                return;
            }
            desc.BindTexture(i < 10 ? i + 1 : i + 2, view);
        }
        auto set = p.device->CreateDescriptorSet(desc);
        if (!set || !set->IsReadyForBinding(p.layout.Get()) ||
            !c.RetainSubmissionResource(Ref<RefCounted>(set)) ||
            !c.RetainSubmissionResource(Ref<RefCounted>(p.constants)) ||
            !c.RetainSubmissionResource(Ref<RefCounted>(p.pipeline)) ||
            !c.RetainSubmissionResource(Ref<RefCounted>(p.layout)) ||
            !p.dependencies.RetainForSubmission(c))
        {
            c.MarkExecutionFailed("Coat filter bindings or dependency retention failed");
            return;
        }
        auto& commands = c.Commands();
        commands.SetPipeline(p.pipeline.Get());
        commands.SetDescriptorSet(0, set.Get());
        if (p.observer && !p.observer->Begin(commands, p.sequence, IncidentStage::Resolve))
        {
            c.MarkExecutionFailed("Coat resolve observation could not begin");
            return;
        }
        commands.Dispatch((p.size.width + 7u) / 8u, (p.size.height + 7u) / 8u, 1u);
        if (p.observer && !p.observer->End(commands, p.sequence, IncidentStage::Resolve))
        {
            c.MarkExecutionFailed("Coat resolve observation did not finish");
            return;
        }
        p.receipt->recorded = true;
    }

    bool CoatFilter::CanCommit(const RenderViewHistoryIdentity& identity) const noexcept
    {
        return !m_pending || (m_recorded.identity == identity && m_pending->recorded &&
                            m_pending->signal != 0 && !m_pending->failed);
    }

    void CoatFilter::Commit(const RenderViewHistoryIdentity& identity) noexcept
    {
        if (!m_pending)
            return;
        if (!CanCommit(identity))
        {
            Abandon();
            return;
        }
        m_read ^= 1u;
        m_initialized = true;
        m_prior = m_recorded;
        m_pending.reset();
        m_recorded = {};
    }

    void CoatFilter::Abandon() noexcept
    {
        // The graph owns physical lifetime once recorded. Never infer the
        // terminal state of a texture from a rejected presentation.
        if (m_pending)
            Shutdown();
    }

    void CoatFilter::Shutdown() noexcept
    {
        m_pending.reset();
        m_device = nullptr;
        m_size = {};
        m_history = {};
        m_read = 0;
        m_initialized = false;
        m_recorded = {};
        m_prior = {};
    }
}
