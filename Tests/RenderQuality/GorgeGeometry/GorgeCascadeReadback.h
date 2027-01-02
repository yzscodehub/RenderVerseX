#pragma once

#include "GorgeRocks.h"

#include "Core/Hash/SHA256.h"
#include "RHI/RHIBuffer.h"
#include "RHI/RHIDevice.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Passes/RenderPassRecordContext.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <locale>
#include <memory>
#include <span>
#include <string>
#include <utility>

namespace RVX::GorgeLab
{
    class CascadeReadback;
    inline std::atomic<CascadeReadback*> currentCascadeReadback{nullptr};

    class CascadeReadback final
    {
        static constexpr size_t LayerCount = 3;
        static constexpr uint32 PixelBytes = sizeof(float32);
        static_assert(PixelBytes == 4);

        struct CopyState
        {
            std::array<RHIBufferRef, LayerCount> readbacks;
            uint32 extent = 0;
            uint32 rowBytes = 0;
            uint32 rowPitch = 0;
            float32 clear = 0;
            std::atomic<bool> recorded{false};
        };

        struct CopyPass
        {
            std::shared_ptr<CopyState> state;
            std::array<RGTextureHandle, LayerCount> sources;
            std::array<RGBufferHandle, LayerCount> destinations;
        };

        struct LayerSummary
        {
            std::string sha256;
            uint64 covered = 0;
        };

    public:
        CascadeReadback(IRHIDevice& device, uint64 sequence, uint64 request)
            : m_device(device), m_sequence(sequence), m_request(request)
        {
            Check(sequence && request && device.GetBackendType() == RHIBackendType::DX12,
                  "Gorge cascade capture requires a requested DX12 frame");
            CascadeReadback* empty = nullptr;
            Check(currentCascadeReadback.compare_exchange_strong(empty, this),
                  "Overlapping Gorge cascade captures");
        }

        ~CascadeReadback() { currentCascadeReadback.store(nullptr); }
        CascadeReadback(const CascadeReadback&) = delete;
        CascadeReadback& operator=(const CascadeReadback&) = delete;

        void Record(RenderGraph& graph, const RenderPassRecordIdentity& identity,
                    std::span<const RGTextureHandle> cascadeLayers, uint32 extent, float32 clear)
        {
            Check(identity.Matches(graph) && identity.frameSequence == m_sequence && !m_state,
                  "Gorge cascade capture graph or frame mismatch");
            Check(cascadeLayers.size() == LayerCount && extent && (clear == 0.0f || clear == 1.0f) &&
                      extent <= ((std::numeric_limits<uint32>::max)() - 255u) / PixelBytes,
                  "Unexpected Gorge cascade layout");

            auto state = std::make_shared<CopyState>();
            state->extent = extent;
            state->rowBytes = extent * PixelBytes;
            state->rowPitch = (state->rowBytes + 255u) & ~255u;
            state->clear = clear;
            const uint64 size = uint64(state->rowPitch) * extent;
            Check(state->rowPitch >= state->rowBytes && (state->rowPitch % 256u) == 0 &&
                      size <= (std::numeric_limits<size_t>::max)(),
                  "Invalid Gorge cascade readback stride");

            std::array<RGTextureHandle, LayerCount> sources;
            std::array<RGBufferHandle, LayerCount> destinations;
            for (uint32 i = 0; i < LayerCount; ++i)
            {
                sources[i] = cascadeLayers[i];
                const auto& source = sources[i];
                const auto& range = source.subresourceRange;
                const auto* desc = graph.GetTextureDesc(source);
                Check(HasCurrentGraphProvenance(source, identity) &&
                          source.index == sources[0].index && source.hasSubresourceRange &&
                          range.baseMipLevel == 0 && range.mipLevelCount == 1 &&
                          range.baseArrayLayer == i && range.arrayLayerCount == 1 &&
                          range.aspect == RHITextureAspect::Depth &&
                          desc && desc->format == RHIFormat::D32_FLOAT &&
                          desc->width == extent && desc->height == extent &&
                          desc->dimension == RHITextureDimension::Texture2D && desc->depth == 1 &&
                          desc->mipLevels == 1 && desc->arraySize >= LayerCount &&
                          desc->sampleCount == RHISampleCount::Count1 &&
                          HasFlag(desc->usage, RHITextureUsage::CopySrc),
                      "Unexpected Gorge cascade depth subresource");
                RHIBufferDesc buffer;
                buffer.size = size;
                buffer.usage = RHIBufferUsage::CopyDst;
                buffer.memoryType = RHIMemoryType::Readback;
                buffer.debugName = "GorgeCascadeDepthReadback";
                state->readbacks[i] = m_device.CreateBuffer(buffer);
                Check(state->readbacks[i] && state->readbacks[i]->GetSize() >= buffer.size,
                      "Gorge cascade readback allocation failed");
                destinations[i] = graph.ImportBuffer(state->readbacks[i], RHIResourceState::CopyDest);
                Check(destinations[i].IsValid(), "Gorge cascade readback import failed");
            }

            graph.AddPass<CopyPass>(
                "GorgeCascadeReadback", RenderGraphPassType::Copy, RenderGraphQueueAffinity::Graphics,
                [state, sources, destinations](RenderGraphBuilder& builder, CopyPass& pass)
                {
                    pass.state = state;
                    for (size_t i = 0; i < LayerCount; ++i)
                    {
                        pass.sources[i] = builder.Read(sources[i], RHIResourceState::CopySource);
                        pass.destinations[i] = builder.Write(destinations[i], RHIResourceState::CopyDest);
                        builder.SetExportState(pass.destinations[i], RHIResourceState::CopyDest);
                    }
                },
                [](const CopyPass& pass, RenderGraphPassContext& context)
                {
                    bool valid = context.Commands().GetQueueType() == RHICommandQueueType::Graphics;
                    std::array<RHITexture*, LayerCount> textures{};
                    std::array<RHIBuffer*, LayerCount> buffers{};
                    for (size_t i = 0; i < LayerCount && valid; ++i)
                    {
                        textures[i] = context.GetTexture(pass.sources[i]);
                        buffers[i] = context.GetBuffer(pass.destinations[i]);
                        const auto& owner = pass.state->readbacks[i];
                        valid = textures[i] && owner && buffers[i] == owner.Get() &&
                                context.RetainSubmissionResource(Ref<RefCounted>(owner));
                    }
                    if (!valid)
                    {
                        context.MarkExecutionFailed("Gorge cascade copy has invalid graph resources");
                        return;
                    }
                    for (uint32 i = 0; i < LayerCount; ++i)
                    {
                        RHIBufferTextureCopyDesc copy;
                        // One mip, depth plane zero. The array layer is the subresource.
                        copy.textureSubresource = i;
                        copy.bufferRowPitch = pass.state->rowPitch;
                        copy.bufferImageHeight = pass.state->extent;
                        copy.textureRegion = {0, 0, pass.state->extent, pass.state->extent};
                        context.Commands().CopyTextureToBuffer(textures[i], buffers[i], copy);
                    }
                    pass.state->recorded.store(true, std::memory_order_release);
                });
            m_state = std::move(state);
        }

        // The stats owner calls this after exact Graphics completion, Present
        // and the ordinary query and GBuffer readbacks for the same request.
        void Complete() const
        {
            Check(m_state && m_state->recorded.load(std::memory_order_acquire),
                  "Missing Gorge cascade copy");
            wchar_t file[4096]{};
            size_t length = 0;
            Check(_wgetenv_s(&length, file, std::size(file), L"RVX_N0_OUTPUT") == 0 && length && *file,
                  "Missing Gorge cascade output");
            const std::filesystem::path stats(file);
            Check(stats.is_absolute() && std::filesystem::is_regular_file(stats), "Missing Gorge stats receipt");
            const auto path = stats.parent_path() / ("csm-" + std::to_string(m_request) + ".csv");
            Check(!std::filesystem::exists(path), "Gorge cascade output already exists");

            std::array<LayerSummary, LayerCount> summaries;
            for (size_t i = 0; i < LayerCount; ++i)
                summaries[i] = Summarize(*m_state->readbacks[i].Get(), *m_state);

            std::ofstream output;
            output.exceptions(std::ios::failbit | std::ios::badbit);
            output.imbue(std::locale::classic());
            output.open(path, std::ios::binary);
            output << "layer,width,height,sha256,covered\n";
            for (size_t i = 0; i < LayerCount; ++i)
            {
                output << i << ',' << m_state->extent << ',' << m_state->extent << ','
                       << summaries[i].sha256 << ',' << summaries[i].covered << '\n';
            }
            output.close();
        }

    private:
        static LayerSummary Summarize(RHIBuffer& buffer, const CopyState& shape)
        {
            Check(buffer.GetSize() >= uint64(shape.rowPitch) * shape.extent,
                  "Truncated Gorge cascade readback");
            const auto* bytes = static_cast<const uint8*>(buffer.Map());
            Check(bytes != nullptr, "Could not map Gorge cascade depth");
            struct UnmapOnExit
            {
                RHIBuffer& buffer;
                ~UnmapOnExit() { buffer.Unmap(); }
            } unmap{buffer};

            Hash::SHA256Hasher hash;
            uint64 covered = 0;
            for (uint32 y = 0; y < shape.extent; ++y)
            {
                const auto* row = bytes + size_t(y) * shape.rowPitch;
                hash.Update(row, shape.rowBytes);
                for (uint32 x = 0; x < shape.extent; ++x)
                {
                    float32 depth;
                    std::memcpy(&depth, row + size_t(x) * PixelBytes, PixelBytes);
                    Check(std::isfinite(depth), "Non-finite Gorge cascade depth");
                    covered += depth != shape.clear;
                }
            }
            return {hash.FinalizeHex(), covered};
        }

        IRHIDevice& m_device;
        uint64 m_sequence;
        uint64 m_request;
        std::shared_ptr<CopyState> m_state;
    };
}
