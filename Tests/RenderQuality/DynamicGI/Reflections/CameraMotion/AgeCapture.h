#pragma once

// Linked only into the private room-camera diagnostic executable.
#include "Core/Hash/SHA256.h"
#include "RHI/RHIBuffer.h"
#include "RHI/RHIDevice.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/PostProcess/TAA.h"
#include "Resources/RenderSubmissionTracker.h"

#include <atomic>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <locale>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace RVX::RoomAge
{
    constexpr uint32 Width = 2560;
    constexpr uint32 Height = 1440;
    constexpr uint32 Pitch = Width * 8;
    constexpr uint64 PlaneBytes = uint64(Pitch) * Height;
    static_assert(Pitch % 256 == 0 && PlaneBytes % 512 == 0 && std::endian::native == std::endian::little);

    inline void Check(bool ok, const char* reason)
    {
        if (!ok)
            throw std::runtime_error(reason);
    }

    // Only the record/presentation owner accesses Capture. Graph commands and
    // terminal callbacks retain their own state, even if a capture is abandoned.
    class Capture;
    inline std::atomic<Capture*> active{nullptr};

    class Capture final
    {
        struct State final : IRenderGraphExecutionTerminalObserver
        {
            RHIBufferRef buffer;
            RHITextureRef history;
            std::atomic<bool> recorded{false};
            std::atomic<bool> failed{false};
            std::atomic<uint64> submission{0};

            void OnRenderGraphSubmitted(const GPUCompletionToken& token) noexcept override
            {
                if (token.count != 1 || token.points[0].domain != GPUQueueDomain::Graphics ||
                    token.points[0].value == 0 || submission.exchange(token.points[0].value))
                    failed = true;
            }
            void OnRenderGraphAborted() noexcept override { failed = true; }
            void OnRenderGraphDeviceLost() noexcept override { failed = true; }
            void OnRenderGraphRetired() noexcept override {}
        };

        struct Copy
        {
            std::shared_ptr<State> state;
            RGTextureHandle history, output;
            RGBufferHandle destination;
        };

    public:
        static std::filesystem::path OutputPath()
        {
            wchar_t text[4096]{};
            size_t length = 0;
            Check(_wgetenv_s(&length, text, std::size(text), L"RVX_ROOM_AGE_REPORT") == 0,
                  "Cannot read room age report selector");
            if (!length)
                return {};
            const std::filesystem::path path(text);
            Check(path.is_absolute() && path.filename() == L"age.json" &&
                  std::filesystem::is_directory(path.parent_path()) &&
                  !std::filesystem::exists(path) && !std::filesystem::exists(path.parent_path() / "age.bin"),
                  "Room age requires fresh absolute age.json and age.bin paths");
            return path;
        }

        Capture(IRHIDevice& device, uint64 sequence, uint64 surface, uint64 request, std::filesystem::path path)
            : m_device(device), m_sequence(sequence), m_surface(surface), m_request(request), m_path(std::move(path))
        {
            Check(sequence && surface && request && (device.GetBackendType() == RHIBackendType::DX12 ||
                  device.GetBackendType() == RHIBackendType::Vulkan), "Invalid room age frame");
            Capture* empty = nullptr;
            Check(active.compare_exchange_strong(empty,this), "Overlapping room age captures");
        }

        Capture(const Capture&) = delete;
        Capture& operator=(const Capture&) = delete;
        ~Capture() { active.store(nullptr); }

        bool Expect(const RenderPassRecordContext& context, const RenderViewHistoryIdentity& identity,
                    const TAA* owner, RGTextureHandle output)
        {
            if (m_owner || !owner || !identity.IsValid() || identity.previousFrame.frameSequence != m_sequence ||
                identity.previousFrame.surfaceGeneration != m_surface || identity.view.role != ViewRole::Main ||
                identity.view.subViewIndex != 0 || identity.extent.width != Width || identity.extent.height != Height ||
                context.featureFrameIdentity != identity.previousFrame || context.featureViewIdentity != identity.view ||
                context.enableSplitPointLightGIHistory || context.enablePointLightDiffuseGI ||
                context.pointBounceProbe || context.litReflections || !context.identity.IsValid() ||
                context.identity.frameSequence != m_sequence || !context.effectTime.deterministicSeed ||
                !context.view.exposureStateContentHash || !context.view.exposureState.IsValid() ||
                !HasCurrentGraphProvenance(context.view.exposureState,context.identity) ||
                !output.IsValid() || !HasCurrentGraphProvenance(output,context.identity))
                return false;
            m_producer = context.view.exposureStateContentHash;
            m_record = context.identity;
            m_identity = identity;
            m_owner = owner;
            m_output = output;
            m_tick = context.effectTime.simulationTick;
            m_seed = context.effectTime.deterministicSeed;
            return true;
        }

        bool Record(RenderGraph& graph, const TAA* owner, const RenderViewHistoryIdentity& identity,
                    RGTextureHandle history, RGTextureHandle output, const RHITextureRef& allocation,
                    uint32 writeIndex, bool useHistory, DiffuseGIReprojection::Mode mode)
        {
            using Mode = DiffuseGIReprojection::Mode;
            if (m_state || !m_record.Matches(graph) || owner != m_owner || identity != m_identity ||
                !AreSameGraphTextureHandle(output,m_output) || !history.IsValid() || history.index == output.index ||
                !HasCurrentGraphProvenance(history,m_record) || !allocation || writeIndex > 1 || !useHistory ||
                (mode != Mode::CameraMotion && mode != Mode::StaticGrid))
                return false;
            for (const auto handle : {history,output})
            {
                const auto* desc = graph.GetTextureDesc(handle);
                if (!desc || desc->format != RHIFormat::RGBA16_FLOAT || desc->width != Width ||
                    desc->height != Height || desc->mipLevels != 1 || desc->arraySize != 1 ||
                    desc->depth != 1 || desc->dimension != RHITextureDimension::Texture2D ||
                    desc->sampleCount != RHISampleCount::Count1 || !HasFlag(desc->usage,RHITextureUsage::CopySrc))
                    return false;
            }
            auto state = std::make_shared<State>();
            state->history = allocation;
            RHIBufferDesc desc;
            desc.size = PlaneBytes*2;
            desc.memoryType = RHIMemoryType::Readback;
            desc.usage = RHIBufferUsage::CopyDst;
            desc.debugName = "RoomAgeCapture";
            state->buffer = m_device.CreateBuffer(desc);
            if (!state->buffer || state->buffer->GetSize() < desc.size)
                return false;
            const auto destination = graph.ImportBuffer(state->buffer,RHIResourceState::CopyDest);
            if (!destination.IsValid() || !graph.ObserveExecution(state))
                return false;
            graph.AddPass<Copy>("RoomAgeReadback",RenderGraphPassType::Copy,RenderGraphQueueAffinity::Graphics,
                [state,history,output,destination](RenderGraphBuilder& builder, Copy& data)
                {
                    data.state = state;
                    data.history = builder.Read(history,RHIResourceState::CopySource);
                    data.output = builder.Read(output,RHIResourceState::CopySource);
                    data.destination = builder.Write(destination,RHIResourceState::CopyDest);
                    builder.SetExportState(data.destination,RHIResourceState::CopyDest);
                    // Keep the resolve's existing persistent history SRV export.
                },
                [](const Copy& data, RenderGraphPassContext& pass)
                {
                    auto* src = pass.GetTexture(data.history);
                    auto* coverage = pass.GetTexture(data.output);
                    auto* dst = pass.GetBuffer(data.destination);
                    if (!src || !coverage || src == coverage || src != data.state->history.Get() ||
                        !dst || dst != data.state->buffer.Get() ||
                        pass.Commands().GetQueueType() != RHICommandQueueType::Graphics ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(data.state->buffer)) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(data.state->history)))
                    {
                        pass.MarkExecutionFailed("Room age copy lost its history, output or destination");
                        return;
                    }
                    RHIBufferTextureCopyDesc copy;
                    copy.bufferRowPitch = Pitch;
                    copy.bufferImageHeight = Height;
                    copy.textureRegion = {0,0,Width,Height};
                    pass.Commands().CopyTextureToBuffer(src,dst,copy);
                    copy.bufferOffset = PlaneBytes;
                    pass.Commands().CopyTextureToBuffer(coverage,dst,copy);
                    data.state->recorded.store(true,std::memory_order_release);
                });
            m_write = writeIndex;
            m_mode = mode;
            m_state = std::move(state);
            return true;
        }

        void Committed(const TAA* owner, const RenderViewHistoryIdentity& identity, uint32 index,
                       const RHITextureRef& resource, const TAAResolveStats& stats) noexcept
        {
            if (m_committed || !m_state || m_owner != owner || identity != m_identity || index != m_write ||
                resource.Get() != m_state->history.Get() || stats.historyIdentity != identity ||
                !stats.executed || !stats.historySampled || !stats.historyConsumed || !stats.historyCandidatePrepared ||
                !stats.historyCommitted || stats.historyAbandoned || stats.exposureStateContentHash != m_producer)
            {
                m_invalid = true;
                return;
            }
            m_index = index;
            m_current = stats.currentJitterPixels;
            m_previous = stats.previousJitterPixels;
            m_exposure = stats.exposureStateContentHash;
            m_committed = true;
        }

        void Presented(const RenderViewHistoryIdentity& identity, const TAAResolveStats& stats) noexcept
        {
            // Presentation reads the adapted candidate. Diffuse GI reads
            // the previous producer state, earlier in the same graph.
            if (m_presentation || !m_owner || identity.previousFrame != m_identity.previousFrame ||
                identity.view != m_identity.view || stats.historyIdentity != identity || !stats.executed ||
                !stats.historyCommitted || stats.historyAbandoned || !stats.exposureStateContentHash)
            {
                m_invalid = true;
                return;
            }
            m_presentation = stats.exposureStateContentHash;
        }

        void Complete(GPUCompletionPoint point) const
        {
            Check(m_committed && m_presentation && !m_invalid && m_state && !m_state->failed.load() &&
                  m_state->recorded.load(std::memory_order_acquire) && point.domain == GPUQueueDomain::Graphics &&
                  point.value && m_state->submission.load() == point.value && m_index == m_write &&
                  std::isfinite(m_current.x) && std::isfinite(m_current.y) &&
                  std::isfinite(m_previous.x) && std::isfinite(m_previous.y),
                  "Room age lacks exact committed history or completed graph copy");
            const auto bin = m_path.parent_path() / "age.bin";
            Check(!std::filesystem::exists(m_path) && !std::filesystem::exists(bin),"Age evidence already exists");
            std::vector<uint16> packed(size_t(Width)*Height*2);
            RHIBuffer& buffer = *m_state->buffer.Get();
            const auto* bytes = static_cast<const uint8*>(buffer.Map());
            Check(bytes != nullptr,"Room age map failed");
            for (size_t i = 0; i < packed.size()/2; ++i)
            {
                const auto* alpha = bytes + i*8 + 6;
                std::memcpy(&packed[2*i],alpha,2);
                std::memcpy(&packed[2*i+1],alpha+PlaneBytes,2);
            }
            buffer.Unmap();
            const size_t count = packed.size()*sizeof(uint16);
            std::ofstream raw(bin,std::ios::binary);
            raw.exceptions(std::ios::badbit | std::ios::failbit);
            raw.write(reinterpret_cast<const char*>(packed.data()),static_cast<std::streamsize>(count));
            raw.close();
            const auto digest = Hash::FormatSHA256Digest(Hash::ComputeSHA256(packed.data(),count));
            const auto& frame = m_identity.previousFrame;
            const auto& view = m_identity.view;
            std::ofstream out(m_path,std::ios::binary);
            out.exceptions(std::ios::badbit | std::ios::failbit);
            out.imbue(std::locale::classic());
            out << std::setprecision(9)
                << "{\"schema\":\"RVX.RoomAge.Capture.v1\",\"backend\":\""
                << (m_device.GetBackendType()==RHIBackendType::DX12 ? "dx12" : "vulkan")
                << "\",\"width\":" << Width << ",\"height\":" << Height << ",\"bytes\":" << count
                << ",\"rowBytes\":" << Width*4 << ",\"format\":\"RG16_FLOAT\",\"sha256\":\"" << digest
                << "\",\"frame\":" << m_sequence << ",\"request\":" << m_request
                << ",\"tick\":" << m_tick << ",\"seed\":" << m_seed
                << ",\"sceneRevision\":" << frame.sceneRevision << ",\"surfaceGeneration\":" << m_surface
                << ",\"configurationRevision\":" << frame.configurationRevision
                << ",\"sceneRuntimeId\":" << view.sceneRuntimeId << ",\"cameraEntityPacked\":" << view.cameraEntityPacked
                << ",\"subViewIndex\":0,\"role\":\"main\",\"graph\":" << m_record.graphIdentity
                << ",\"recordingGeneration\":" << m_record.graphRecordingGeneration
                << ",\"recordEpoch\":" << m_record.recordEpoch << ",\"temporalEpoch\":" << m_identity.temporalEpoch
                << ",\"mode\":\"" << (m_mode==DiffuseGIReprojection::Mode::CameraMotion ? "CameraMotion" : "StaticGrid")
                << "\",\"historySampled\":true,\"historyCommitted\":true,\"writeIndex\":" << m_write
                << ",\"committedIndex\":" << m_index << ",\"presented\":true,\"completed\":true"
                << ",\"completion\":" << point.value << ",\"domain\":\"graphics\",\"exposureStateContentHash\":" << m_exposure
                << ",\"producerExposureHash\":" << m_producer << ",\"presentationExposureHash\":" << m_presentation
                << ",\"currentJitterPixels\":[" << m_current.x << ',' << m_current.y
                << "],\"previousJitterPixels\":[" << m_previous.x << ',' << m_previous.y << "]}\n";
            out.close();
        }

    private:
        IRHIDevice& m_device;
        uint64 m_sequence, m_surface, m_request;
        std::filesystem::path m_path;
        RenderPassRecordIdentity m_record{};
        RenderViewHistoryIdentity m_identity{};
        const TAA* m_owner = nullptr;
        RGTextureHandle m_output{};
        std::shared_ptr<State> m_state;
        uint64 m_tick = 0, m_exposure = 0, m_producer = 0, m_presentation = 0;
        uint32 m_seed = 0, m_write = 0, m_index = 0;
        Vec2 m_current{}, m_previous{};
        DiffuseGIReprojection::Mode m_mode = DiffuseGIReprojection::Mode::Disabled;
        bool m_committed = false, m_invalid = false;
    };
}
