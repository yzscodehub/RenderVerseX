#pragma once

#include "GorgeRocks.h"

#include "RHI/RHIBuffer.h"
#include "RHI/RHIDevice.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Passes/RenderPassRecordContext.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <utility>

namespace RVX::GorgeLab
{
    class AttachmentFrame;
    inline std::atomic<AttachmentFrame*> currentAttachments{nullptr};

    // Allocated and consumed on the render owner. The copy pass holds its
    // own reference, including across a failed or unpresented submission.
    class AttachmentFrame final
    {
        static constexpr uint32 Width = 2560;
        static constexpr uint32 Height = 1440;
        static constexpr std::array<RHIFormat, 5> Formats{
            RHIFormat::RGBA8_UNORM_SRGB, RHIFormat::RGBA8_UNORM,
            RHIFormat::RGBA16_FLOAT, RHIFormat::R32_UINT, RHIFormat::D32_FLOAT};
        static constexpr std::array<uint32, Formats.size()> BytesPerPixel{4, 4, 8, 4, 4};

        struct CopyState
        {
            std::array<RHIBufferRef, Formats.size()> readbacks;
            std::atomic<bool> recorded{false};
        };

        struct CopyPass
        {
            std::shared_ptr<CopyState> state;
            std::array<RGTextureHandle, Formats.size()> sources;
            std::array<RGBufferHandle, Formats.size()> destinations;
        };

        static constexpr uint32 RowBytes(size_t index)
        {
            return Width * BytesPerPixel[index];
        }

        static constexpr uint32 RowPitch(size_t index)
        {
            return (RowBytes(index) + 255u) & ~255u;
        }

    public:
        AttachmentFrame(IRHIDevice& device, uint64 sequence, uint64 request)
            : m_device(device), m_sequence(sequence), m_request(request)
        {
            Check(sequence && request && device.GetBackendType() == RHIBackendType::DX12,
                  "Gorge attachments require a requested DX12 frame");
            AttachmentFrame* empty = nullptr;
            Check(currentAttachments.compare_exchange_strong(empty, this),
                  "Overlapping Gorge attachment frames");
        }

        ~AttachmentFrame() { currentAttachments.store(nullptr); }
        AttachmentFrame(const AttachmentFrame&) = delete;
        AttachmentFrame& operator=(const AttachmentFrame&) = delete;

        void Record(RenderGraph& graph, const RenderPassRecordIdentity& identity,
                    std::array<RGTextureHandle, Formats.size()> sources)
        {
            Check(identity.Matches(graph) && identity.frameSequence == m_sequence && !m_state,
                  "Gorge attachment graph or frame mismatch");
            auto state = std::make_shared<CopyState>();
            std::array<RGBufferHandle, Formats.size()> destinations;
            for (size_t i = 0; i < sources.size(); ++i)
            {
                const auto* desc = graph.GetTextureDesc(sources[i]);
                Check(desc && desc->format == Formats[i] && desc->width == Width &&
                          desc->height == Height && desc->dimension == RHITextureDimension::Texture2D &&
                          desc->arraySize == 1 && desc->mipLevels == 1 && desc->depth == 1 &&
                          desc->sampleCount == RHISampleCount::Count1 &&
                          HasFlag(desc->usage, RHITextureUsage::CopySrc),
                      "Unexpected Gorge attachment descriptor");
                RHIBufferDesc buffer;
                buffer.size = uint64(RowPitch(i)) * Height;
                buffer.usage = RHIBufferUsage::CopyDst;
                buffer.memoryType = RHIMemoryType::Readback;
                buffer.debugName = "GorgeAttachmentReadback";
                state->readbacks[i] = m_device.CreateBuffer(buffer);
                Check(state->readbacks[i] && state->readbacks[i]->GetSize() >= buffer.size,
                      "Gorge attachment readback allocation failed");
                destinations[i] = graph.ImportBuffer(state->readbacks[i], RHIResourceState::CopyDest);
                Check(destinations[i].IsValid(), "Gorge attachment readback import failed");
            }

            // On this D32 surface both declarations copy the same subresource.
            // The explicit range is the primary mixed-range regression case.
#if !defined(RVX_GORGE_WHOLE_DEPTH)
            sources.back().hasSubresourceRange = true;
            sources.back().subresourceRange = {0, 1, 0, 1, RHITextureAspect::Depth};
#endif
            graph.AddPass<CopyPass>(
                "GorgeAttachmentReadback", RenderGraphPassType::Copy, RenderGraphQueueAffinity::Graphics,
                [sources, destinations, state](RenderGraphBuilder& builder, CopyPass& pass)
                {
                    pass.state = state;
                    for (size_t i = 0; i < sources.size(); ++i)
                    {
                        pass.sources[i] = builder.Read(sources[i], RHIResourceState::CopySource);
                        pass.destinations[i] = builder.Write(destinations[i], RHIResourceState::CopyDest);
                        builder.SetExportState(pass.destinations[i], RHIResourceState::CopyDest);
                    }
                },
                [](const CopyPass& pass, RenderGraphPassContext& context)
                {
                    bool valid = context.Commands().GetQueueType() == RHICommandQueueType::Graphics;
                    std::array<RHITexture*, Formats.size()> textures{};
                    std::array<RHIBuffer*, Formats.size()> buffers{};
                    for (size_t i = 0; i < textures.size() && valid; ++i)
                    {
                        textures[i] = context.GetTexture(pass.sources[i]);
                        buffers[i] = context.GetBuffer(pass.destinations[i]);
                        const auto& owner = pass.state->readbacks[i];
                        valid = textures[i] && buffers[i] == owner.Get() &&
                                context.RetainSubmissionResource(Ref<RefCounted>(owner));
                    }
                    if (!valid)
                    {
                        context.MarkExecutionFailed("Gorge attachment readback has invalid resources");
                        return;
                    }

                    for (size_t i = 0; i < textures.size(); ++i)
                    {
                        RHIBufferTextureCopyDesc copy;
                        copy.bufferRowPitch = RowPitch(i);
                        copy.bufferImageHeight = Height;
                        copy.textureRegion = {0, 0, Width, Height};
                        context.Commands().CopyTextureToBuffer(textures[i], buffers[i], copy);
                    }
                    pass.state->recorded.store(true, std::memory_order_release);
                });
            m_state = std::move(state);
        }

        // The host calls this only after exact completion, successful Present,
        // and the ordinary Gorge stats checks for the same capture request.
        void Complete() const
        {
            Check(m_state && m_state->recorded.load(std::memory_order_acquire),
                  "Missing recorded Gorge attachment readback");
            wchar_t file[4096]{};
            size_t length = 0;
            Check(_wgetenv_s(&length, file, std::size(file), L"RVX_N0_OUTPUT") == 0 && length && *file,
                  "Missing Gorge attachment output");
            const std::filesystem::path stats(file);
            Check(stats.is_absolute() && std::filesystem::is_regular_file(stats),
                  "Missing Gorge stats receipt");

            std::array<std::filesystem::path, Formats.size()> paths;
            for (size_t i = 0; i < paths.size(); ++i)
            {
                paths[i] = stats.parent_path() /
                    ("gbuffer-" + std::to_string(m_request) + "-" + std::to_string(i) + ".bin");
                Check(!std::filesystem::exists(paths[i]), "Gorge attachment output already exists");
            }

            for (size_t i = 0; i < paths.size(); ++i)
            {
                RHIBuffer& buffer = *m_state->readbacks[i].Get();
                const auto* bytes = static_cast<const char*>(buffer.Map());
                Check(bytes != nullptr, "Gorge attachment readback map failed");
                struct UnmapOnExit
                {
                    RHIBuffer& buffer;
                    ~UnmapOnExit() { buffer.Unmap(); }
                } unmap{buffer};
                std::ofstream output;
                output.exceptions(std::ios::failbit | std::ios::badbit);
                output.open(paths[i], std::ios::binary);
                for (uint32 row = 0; row < Height; ++row)
                    output.write(bytes + uint64(row) * RowPitch(i), RowBytes(i));
                output.close();
            }
        }

    private:
        IRHIDevice& m_device;
        uint64 m_sequence;
        uint64 m_request;
        std::shared_ptr<CopyState> m_state;
    };
}
