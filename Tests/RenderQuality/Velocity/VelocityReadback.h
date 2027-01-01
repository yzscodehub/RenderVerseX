#pragma once

#include "Core/Hash/SHA256.h"
#include "RHI/RHIBuffer.h"
#include "RHI/RHIDevice.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Resources/RenderSubmissionTracker.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <locale>
#include <memory>
#include <stdexcept>
#include <utility>

namespace RVX::VelocityLab
{
    class Readback;
    inline std::atomic<Readback*> active{nullptr};

    inline void Check(bool condition, const char* reason)
    {
        if (!condition)
            throw std::runtime_error(reason);
    }

    class Readback final
    {
        static constexpr uint32 Width = 2560;
        static constexpr uint32 Height = 1440;
        static constexpr uint32 RowBytes = Width * 4;
        static constexpr uint32 RowPitch = (RowBytes + 255u) & ~255u;
        static constexpr uint64 Bytes = uint64(RowPitch) * Height;

        // The execution retains this owner before the frame can leave the
        // render thread. Retirement may precede the CPU capture proof check.
        struct CopyState final : IRenderGraphExecutionTerminalObserver
        {
            RHIBufferRef readback;
            std::atomic<bool> recorded{false};
            GPUCompletionPoint submitted{};

            void OnRenderGraphSubmitted(const GPUCompletionToken& token) noexcept override
            {
                if (token.count == 1 && token.points[0].domain == GPUQueueDomain::Graphics)
                    submitted = token.points[0];
            }
            void OnRenderGraphAborted() noexcept override { submitted = {}; }
            void OnRenderGraphDeviceLost() noexcept override { submitted = {}; }
            void OnRenderGraphRetired() noexcept override {}
        };

        struct CopyPass
        {
            std::shared_ptr<CopyState> state;
            RGTextureHandle source;
            RGBufferHandle destination;
            RenderPassRecordIdentity identity;
            std::shared_ptr<const RenderPassRecordResults> results;
        };

    public:
        static std::filesystem::path OutputPath()
        {
            wchar_t value[4096]{};
            size_t length = 0;
            Check(_wgetenv_s(&length, value, std::size(value), L"RVX_C7_OUTPUT") == 0,
                  "Invalid C7 velocity output path");
            if (!length || !*value)
                return {};
            std::filesystem::path path(value);
            Check(path.is_absolute() && path.filename() == L"velocity.csv" &&
                      std::filesystem::is_directory(path.parent_path()),
                  "C7 requires an absolute velocity.csv path in an existing capture directory");
            return path;
        }

        Readback(IRHIDevice& device, uint64 sequence, uint64 request, std::filesystem::path output)
            : m_device(device), m_sequence(sequence), m_request(request), m_output(std::move(output))
        {
            Check(sequence && request && device.GetBackendType() == RHIBackendType::DX12,
                  "C7 requires a requested DX12 frame");
            Readback* empty = nullptr;
            Check(active.compare_exchange_strong(empty, this), "Overlapping C7 capture frames");
        }

        ~Readback() { active.store(nullptr); }
        Readback(const Readback&) = delete;
        Readback& operator=(const Readback&) = delete;

        void Record(RenderGraph& graph, const RenderPassRecordIdentity& identity, RGTextureHandle source,
                    std::shared_ptr<const RenderPassRecordResults> results)
        {
            Check(!m_state && identity.Matches(graph) && identity.frameSequence == m_sequence &&
                      results && results->identity == identity,
                  "C7 velocity producer graph or frame is mismatched");
            const auto* desc = graph.GetTextureDesc(source);
            Check(HasCurrentGraphProvenance(source, identity) && desc &&
                      desc->width == Width && desc->height == Height && desc->depth == 1 &&
                      desc->arraySize == 1 && desc->mipLevels == 1 &&
                      desc->dimension == RHITextureDimension::Texture2D &&
                      desc->format == RHIFormat::RG16_FLOAT && desc->sampleCount == RHISampleCount::Count1 &&
                      HasFlag(desc->usage, RHITextureUsage::CopySrc),
                  "C7 expected the full 2K RG16_FLOAT velocity texture");

            auto state = std::make_shared<CopyState>();
            RHIBufferDesc buffer;
            buffer.size = Bytes;
            buffer.usage = RHIBufferUsage::CopyDst;
            buffer.memoryType = RHIMemoryType::Readback;
            buffer.debugName = "C7VelocityReadback";
            state->readback = m_device.CreateBuffer(buffer);
            Check(state->readback && state->readback->GetSize() >= Bytes, "C7 readback allocation failed");
            const auto destination = graph.ImportBuffer(state->readback, RHIResourceState::CopyDest);
            Check(destination.IsValid() && graph.ObserveExecution(state), "C7 readback graph registration failed");
            graph.AddPass<CopyPass>(
                "C7VelocityReadback", RenderGraphPassType::Copy, RenderGraphQueueAffinity::Graphics,
                [state, source, destination, identity, results = std::move(results)]
                (RenderGraphBuilder& builder, CopyPass& pass)
                {
                    pass.state = state;
                    pass.source = builder.Read(source, RHIResourceState::CopySource);
                    pass.destination = builder.Write(destination, RHIResourceState::CopyDest);
                    builder.SetExportState(pass.destination, RHIResourceState::CopyDest);
                    pass.identity = identity;
                    pass.results = results;
                },
                [](const CopyPass& pass, RenderGraphPassContext& context)
                {
                    const auto& stats = pass.results->objectVelocityStats;
                    auto* sourceTexture = context.GetTexture(pass.source);
                    auto* destinationBuffer = context.GetBuffer(pass.destination);
                    if (context.Commands().GetQueueType() != RHICommandQueueType::Graphics ||
                        !stats.velocityRecorded || !stats.drawCount ||
                        !stats.MatchesVelocityTarget(pass.source, pass.identity) ||
                        !sourceTexture || !destinationBuffer || destinationBuffer != pass.state->readback.Get() ||
                        !context.RetainSubmissionResource(Ref<RefCounted>(pass.state->readback)))
                    {
                        context.MarkExecutionFailed("C7 requires actual ObjectVelocity draws and the exact readback");
                        return;
                    }
                    RHIBufferTextureCopyDesc copy;
                    copy.bufferRowPitch = RowPitch;
                    copy.bufferImageHeight = Height;
                    copy.textureRegion = {0, 0, Width, Height};
                    context.Commands().CopyTextureToBuffer(sourceTexture, destinationBuffer, copy);
                    pass.state->recorded.store(true, std::memory_order_release);
                });
            m_state = std::move(state);
        }

        // Called on the render owner only after the matching color capture
        // and GetSubmissionTracker both report successful completion.
        void Complete(GPUCompletionPoint completion) const
        {
            Check(m_state && m_state->recorded.load(std::memory_order_acquire) &&
                      completion.domain == GPUQueueDomain::Graphics && completion.value &&
                      completion == m_state->submitted,
                  "C7 velocity readback lacks its exact submitted copy");
            RHIBuffer& buffer = *m_state->readback.Get();
            Check(buffer.GetSize() >= Bytes, "C7 velocity readback was truncated");
            const auto* bytes = static_cast<const uint8*>(buffer.Map());
            Check(bytes != nullptr, "C7 velocity readback mapping failed");
            struct UnmapOnExit
            {
                RHIBuffer& buffer;
                ~UnmapOnExit() { buffer.Unmap(); }
            } unmap{buffer};

            Hash::SHA256Hasher digest;
            uint64 nonzero = 0;
            for (uint32 y = 0; y < Height; ++y)
            {
                const auto* row = bytes + uint64(y) * RowPitch;
                digest.Update(row, RowBytes);
                for (uint32 x = 0; x < Width; ++x)
                {
                    uint32 pixel = 0;
                    std::memcpy(&pixel, row + x * sizeof(pixel), sizeof(pixel));
                    nonzero += (pixel & 0x7fff7fffu) != 0;
                }
            }
            const bool first = m_request == 1;
            Check(first ? !std::filesystem::exists(m_output) : std::filesystem::is_regular_file(m_output),
                  "Missing prior C7 row or capture output already exists");
            std::ofstream csv;
            csv.exceptions(std::ios::failbit | std::ios::badbit);
            csv.imbue(std::locale::classic());
            csv.open(m_output, std::ios::binary | std::ios::app);
            if (first)
                csv << "sequence,request,completion,width,height,format,rowBytes,sha256,nonzero\n";
            csv << m_sequence << ',' << m_request << ',' << completion.value << ',' << Width << ','
                << Height << ",RG16_FLOAT," << RowBytes << ',' << digest.FinalizeHex() << ',' << nonzero << '\n';
            csv.close();
        }

    private:
        IRHIDevice& m_device;
        uint64 m_sequence;
        uint64 m_request;
        std::filesystem::path m_output;
        std::shared_ptr<CopyState> m_state;
    };
}
