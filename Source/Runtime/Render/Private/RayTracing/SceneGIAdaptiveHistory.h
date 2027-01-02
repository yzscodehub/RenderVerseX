#pragma once

#include "RayTracing/SceneGISurfaceIdentity.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Graph/RenderGraphExecution.h"
#include "Resources/RenderSubmissionTracker.h"

#include <array>
#include <atomic>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace RVX::SceneGIAdaptive
{
    struct HistoryTestAccess;

    namespace Detail
    {
        // The guide contains geometry only. Lighting changes still force a
        // full-density observation before permitting the new sharing policy.
        struct Identity
        {
            RenderViewIdentity view{};
            RenderOutputExtent extent{};
            RenderSceneGISamplingSettings sampling{};
            uint64 database = 0, scene = 0, world = 0, resources = 0;
            uint64 configuration = 0, surface = 0, epoch = 0, cut = 0;
            uint32 seed = 0;
            float iblIntensity = 0;
            SceneGISurface::WorldTexture environment{};
            std::vector<SceneGISurface::WorldLight> lights;
            bool operator==(const Identity&) const = default;
        };

        inline bool Capture(const RenderPassRecordContext& context, uint64 resourceRevision, Identity& key)
        {
            const auto& scene = context.renderScene;
            const auto& frame = context.featureFrameIdentity;
            const auto& plan = context.lightingPlan;
            const auto& lighting = context.lightingResources;
            const auto& mode = context.sceneGISampling;
            if (!scene || !resourceRevision || !frame.IsValid() || !context.featureViewIdentity.IsValid() ||
                frame.frameSequence != context.identity.frameSequence || !context.HasValidSceneGISampling() ||
                mode.adaptiveMode == RenderSceneGIAdaptiveMode::Disabled || !mode.HasValidAdaptiveMode() ||
                !plan || !plan->IsValid() || plan->GetFrameIdentity() != frame ||
                plan->GetViewIdentity() != context.featureViewIdentity || !lighting || !lighting->IsComplete() ||
                !lighting->HasCurrentGraphResources(context.identity) || !lighting->textureIBLEnabled ||
                !lighting->MatchesEnvironmentGraphHandles(context.view) ||
                lighting->lightingPlanIdentity != plan->GetIdentityHash())
                return false;
            const auto& header = scene->GetAcceptedHeader();
            const auto& receipt = scene->GetPendingPresentedSceneReceipt();
            const auto& view = scene->GetView();
            const auto& sky = lighting->environmentIBLPrefilteredView;
            if (!receipt.IsStructurallyValid() || receipt.completedPresentedFrameSequence != frame.frameSequence ||
                receipt.requiredSceneRevision != frame.sceneRevision || receipt.appliedSceneRevision != frame.sceneRevision ||
                header.sequence != frame.frameSequence || header.requiredSceneRevision != frame.sceneRevision ||
                header.surfaceGeneration != frame.surfaceGeneration || header.configurationRevision != frame.configurationRevision ||
                !header.worldRevision || !header.temporalEpoch || !header.deterministicSeed ||
                header.deterministicSeed != context.effectTime.deterministicSeed ||
                !header.outputWidth || !header.outputHeight || header.outputWidth != context.view.viewportWidth ||
                header.outputHeight != context.view.viewportHeight || !view.cameraCutRevision ||
                view.identity != context.featureViewIdentity || !sky || !sky->GetTexture() ||
                !sky->GetTexture()->GetResourceInstanceId().IsValid() ||
                context.view.textureIBLIntensity != plan->GetIBLRequest().normalizedIntensity)
                return false;
            key.view = view.identity;
            key.extent = {header.outputWidth, header.outputHeight};
            key.sampling = mode;
            key.database = receipt.databaseInstanceId;
            key.scene = frame.sceneRevision;
            key.world = header.worldRevision;
            key.resources = resourceRevision;
            key.configuration = frame.configurationRevision;
            key.surface = frame.surfaceGeneration;
            key.epoch = header.temporalEpoch;
            key.cut = view.cameraCutRevision;
            key.seed = header.deterministicSeed;
            key.iblIntensity = context.view.textureIBLIntensity;
            key.environment = {sky->GetTexture()->GetResourceInstanceId(), resourceRevision,
                               sky->GetFormat(), sky->GetSubresourceRange()};
            // Plan identity includes the frame sequence. Compare the actual
            // ordered light values, including admitted particle lights.
            key.lights.reserve(1u + plan->GetLocalLights().size());
            if (const auto* sun = plan->GetPrimaryDirectionalLight()) key.lights.push_back({*sun});
            for (const auto& light : plan->GetLocalLights()) key.lights.push_back({light});
            return true;
        }

        inline RenderOutputExtent Half(RenderOutputExtent size) noexcept
        {
            return {size.width / 2u + size.width % 2u, size.height / 2u + size.height % 2u};
        }

        inline bool IsGuide(const RHITexture* texture, RenderOutputExtent size) noexcept
        {
            return texture && texture->GetResourceInstanceId().IsValid() &&
                   texture->GetDimension() == RHITextureDimension::Texture2D &&
                   texture->GetWidth() == size.width && texture->GetHeight() == size.height &&
                   texture->GetFormat() == RHIFormat::RGBA32_UINT && texture->GetDepth() == 1u &&
                   texture->GetMipLevels() == 1u && texture->GetArraySize() == 1u &&
                   texture->GetSampleCount() == RHISampleCount::Count1 &&
                   HasFlag(texture->GetUsage(), RHITextureUsage::ShaderResource) &&
                   HasFlag(texture->GetUsage(), RHITextureUsage::UnorderedAccess);
        }

        // Observers may outlive the owner. A late rejection invalidates only
        // descendants of this chain, never an independent cold restart.
        struct Chain { std::atomic<bool> failed{false}; };

        struct Receipt final : IRenderGraphExecutionTerminalObserver
        {
            std::shared_ptr<Chain> chain;
            uint64 sequence = 0, source = 0;
            RenderOutputExtent size{};
            RHIResourceInstanceId read{}, write{};
            RGTextureHandle previous{}, current{};
            std::atomic<bool> recorded{false};
            std::atomic<uint64> signal{0};

            void OnRenderGraphSubmitted(const GPUCompletionToken& token) noexcept override
            {
                if (!recorded || token.count != 1u || token.points[0].domain != GPUQueueDomain::Graphics ||
                    !token.points[0].value || signal.exchange(token.points[0].value))
                    chain->failed = true;
            }
            void OnRenderGraphAborted() noexcept override { chain->failed = true; }
            void OnRenderGraphDeviceLost() noexcept override { chain->failed = true; }
            void OnRenderGraphRetired() noexcept override { if (!signal) chain->failed = true; }
        };
    }

    struct Recording
    {
        RGTextureHandle previous{}, current{};
        uint64 sourceFrame = 0;

        [[nodiscard]] bool Matches(const RHITexture* read, const RHITexture* write) const noexcept
        {
            return Exact() && !m_receipt->chain->failed && read != write &&
                   Detail::IsGuide(read, m_receipt->size) && Detail::IsGuide(write, m_receipt->size) &&
                   read->GetResourceInstanceId() == m_receipt->read &&
                   write->GetResourceInstanceId() == m_receipt->write;
        }

        void MarkRecorded() const noexcept
        {
            if (m_receipt && (!Exact() || m_receipt->recorded.exchange(true)))
                m_receipt->chain->failed = true;
        }

    private:
        friend class History;
        friend struct HistoryTestAccess;
        std::shared_ptr<Detail::Receipt> m_receipt;
        [[nodiscard]] bool Exact() const noexcept
        {
            return m_receipt && sourceFrame == m_receipt->source &&
                   AreSameGraphTextureHandle(previous, m_receipt->previous) &&
                   AreSameGraphTextureHandle(current, m_receipt->current);
        }
    };

    class History final
    {
    public:
        History() = default;
        History(const History&) = delete;
        History& operator=(const History&) = delete;

        [[nodiscard]] bool Prepare(Recording& recording, IRHIDevice& device, RenderFeatureGraphBuilder& graph,
            const RenderPassRecordContext& context, uint64 previousPresentedSequence,
            uint64 resourceRevision, std::string& error)
        try
        {
            recording = {};
            error.clear();
            Detail::Identity key;
            const auto& id = context.identity;
            const RenderGraphBlackboardProvenance expected{
                id.graphIdentity, id.graphRecordingGeneration, id.frameSequence, id.viewOrdinal, id.recordEpoch};
            if (!graph.IsValid() || !context.MatchesTargetGraph(graph.GetGraph()) ||
                graph.GetProvenance() != expected || !Detail::Capture(context, resourceRevision, key))
                return Fail(error, "Adaptive GI requires a current view, scene and frozen lighting");
            // Rejected or unresolved work cannot prove the terminal state of
            // either slot. Old graph imports retain their own allocations.
            if (NeedsStorage(&device, key.extent))
            {
                Invalidate();
                const auto size = Detail::Half(key.extent);
                auto desc = RHITextureDesc::Texture2D(size.width, size.height, RHIFormat::RGBA32_UINT,
                    RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess);
                desc.debugName = "SceneGIAdaptiveGuide";
                for (auto& guide : m_guides) guide = device.CreateTexture(desc);
                m_device = &device;
            }
            if (context.view.resetTemporalHistory || !context.view.previousViewProjectionValid ||
                context.renderScene->GetAcceptedHeader().explicitDiscontinuity)
                previousPresentedSequence = 0;
            return Register(recording, *id.graph, graph, std::move(key), id.frameSequence,
                            previousPresentedSequence, error);
        }
        catch (const std::bad_alloc&)
        {
            return Fail(error, "Adaptive GI guide allocation failed");
        }

        [[nodiscard]] bool Presented(const Recording& recording, bool accepted,
                                     const GPUCompletionToken& completion) noexcept
        {
            if (!m_pending || recording.m_receipt != m_pending) return false;
            // Present may still report success after graph commit failed.
            // A usable frame must refer to the same submitted graphics join.
            if (!accepted || !recording.Exact() || m_pending->chain->failed ||
                !m_pending->recorded || !m_pending->signal || completion.count != 1u ||
                completion.points[0].domain != GPUQueueDomain::Graphics ||
                completion.points[0].value != m_pending->signal)
            {
                Invalidate();
                return false;
            }
            m_committed = std::move(m_candidate);
            m_sequence = m_pending->sequence;
            m_read ^= 1u;
            m_pending.reset();
            return true;
        }

        void Reject(const Recording& recording) noexcept
        {
            if (recording.m_receipt && recording.m_receipt->chain == m_chain)
                Invalidate();
        }

        void Invalidate() noexcept
        {
            if (m_chain) m_chain->failed = true;
            m_pending.reset();
            m_chain.reset();
            m_guides = {};
            m_committed = {};
            m_candidate = {};
            m_device = nullptr;
            m_sequence = 0;
            m_read = 0;
        }

    private:
        friend struct HistoryTestAccess;

        bool NeedsStorage(const IRHIDevice* device, RenderOutputExtent extent) const noexcept
        {
            return m_pending || (m_chain && m_chain->failed) || m_device != device || m_committed.extent != extent;
        }

        bool Fail(std::string& error, const char* reason)
        {
            Invalidate();
            error = reason;
            return false;
        }

        bool Register(Recording& recording, RenderGraph& owner, RenderFeatureGraphBuilder& graph,
                      Detail::Identity&& key, uint64 sequence, uint64 prior, std::string& error)
        {
            const auto size = Detail::Half(key.extent);
            const auto& read = m_guides[m_read];
            const auto& write = m_guides[m_read ^ 1u];
            if (!Detail::IsGuide(read.Get(), size) || !Detail::IsGuide(write.Get(), size) ||
                read->GetResourceInstanceId() == write->GetResourceInstanceId())
                return Fail(error, "Adaptive GI needs distinct half-resolution RGBA32_UINT guides");
            const bool continuous = m_sequence && prior == m_sequence && sequence > prior &&
                sequence - prior == 1u && m_chain && !m_chain->failed && m_committed == key;
            if (!continuous) m_chain = std::make_shared<Detail::Chain>();
            auto receipt = std::make_shared<Detail::Receipt>();
            receipt->chain = m_chain;
            receipt->sequence = sequence;
            receipt->source = continuous ? prior : 0;
            receipt->size = size;
            receipt->read = read->GetResourceInstanceId();
            receipt->write = write->GetResourceInstanceId();
            constexpr auto stage = RHIShaderStage::Compute;
            const auto import = [&](const RHITextureRef& texture, const char* name)
            {
                const RGImportedResourceMetadata metadata{name, RGImportedResourceClass::History};
                if (!m_sequence)
                    return graph.ImportTexture(texture, RHIResourceState::Undefined, metadata);
                return graph.ImportTexture(texture, MakeRHITextureAccessSnapshot(
                    RHIResourceState::ShaderResource, stage, GPUQueueDomain::Graphics), metadata);
            };
            receipt->previous = import(read, "AdaptiveGIPreviousGuide");
            receipt->current = import(write, "AdaptiveGICurrentGuide");
            if (!receipt->previous.IsValid() || !receipt->current.IsValid() ||
                receipt->previous.index == receipt->current.index || !owner.ObserveExecution(receipt))
                return Fail(error, "Adaptive GI guide imports or submission observer unavailable");
            // The read slot may also move to asynchronous compute. Join both
            // resources back to the terminal graphics queue before swapping.
            const auto boundary = MakeRHIAccessSnapshot(RHIResourceState::ShaderResource, stage, GPUQueueDomain::Graphics);
            graph.SetExportAccess(receipt->previous, boundary);
            graph.SetExportAccess(receipt->current, boundary);
            m_candidate = std::move(key);
            m_pending = receipt;
            recording.previous = receipt->previous;
            recording.current = receipt->current;
            recording.sourceFrame = receipt->source;
            recording.m_receipt = std::move(receipt);
            return true;
        }

        IRHIDevice* m_device = nullptr;
        std::array<RHITextureRef, 2> m_guides{};
        Detail::Identity m_committed{}, m_candidate{};
        std::shared_ptr<Detail::Chain> m_chain;
        std::shared_ptr<Detail::Receipt> m_pending;
        uint64 m_sequence = 0;
        uint32 m_read = 0;
    };
}
