#pragma once

#include "Render/Graph/RenderGraph.h"
#include "Render/VirtualGeometry/VirtualGeometrySurfaces.h"

#include <array>
#include <cstddef>
#include <limits>
#include <memory>
#include <mutex>

namespace RVX
{
    // One color request and one graph definition. Register after all velocity
    // writers. Existing source export states remain owned by their producers.
    class VirtualGeometrySurfaceCapture final :
        public std::enable_shared_from_this<VirtualGeometrySurfaceCapture>
    {
    public:
        [[nodiscard]] bool AddReadback(RenderGraph& graph, IRHIDevice& device,
            const std::array<RGTextureHandle, 6>& sources, uint64 frame, uint64 request,
            uint32 width, uint32 height)
        {
            const std::scoped_lock lock(m_mutex);
            const auto owner = weak_from_this().lock();
            const uint32 limit = device.GetCapabilities().maxTextureSize2D;
            if (!owner || m_state != State::Empty || !frame || !request ||
                !width || !height || width > limit || height > limit)
                return Reject();

            const size_t before = graph.GetRecordedPassCount();
            for (size_t i = 0; i < before; ++i)
                if (graph.GetRecordedPassName(i) == RVX_PASS_NAME) return Reject();

            m_identity = {frame, request, width, height, {}};
            constexpr uint64 maxBytes = (std::numeric_limits<size_t>::max)();
            for (size_t i = 0; i < sources.size(); ++i)
            {
                // GetTextureDesc also checks graph identity and recording generation.
                const auto* desc = graph.GetTextureDesc(sources[i]);
                if (!desc || sources[i].hasSubresourceRange || desc->format != RVX_FORMATS[i] ||
                    desc->dimension != RHITextureDimension::Texture2D || desc->sampleCount != RHISampleCount::Count1 ||
                    desc->width != width || desc->height != height || desc->depth != 1 ||
                    desc->arraySize != 1 || desc->mipLevels != 1 || !ValidUsage(i, desc->usage))
                    return Reject();
                for (size_t j = 0; j < i; ++j)
                    if (sources[i].index == sources[j].index) return Reject();

                // D3D12 placed footprints require 512-byte offsets and 256-byte rows.
                // Both are multiples of every texel size used by Vulkan here.
                const uint64 row = uint64{width} * GetFormatBytesPerPixel(desc->format);
                const uint64 pitch = (row + 255u) & ~uint64{255u};
                if (!row || pitch > (std::numeric_limits<uint32>::max)() || m_totalBytes > maxBytes - 511u)
                    return Reject();
                const uint64 offset = (m_totalBytes + 511u) & ~uint64{511u};
                if (pitch > (maxBytes - offset) / height) return Reject();
                m_planes[i] = {offset, static_cast<uint32>(pitch), static_cast<uint32>(row)};
                m_totalBytes = offset + pitch * height;
            }

            RHIBufferDesc desc;
            desc.size = m_totalBytes;
            desc.usage = RHIBufferUsage::CopyDst;
            desc.memoryType = RHIMemoryType::Readback;
            desc.debugName = "VirtualGeometrySurfaceStaging";
            m_staging = device.CreateBuffer(desc);
            if (!ValidStaging()) return Reject();
            const auto target = graph.ImportBuffer(m_staging, RHIResourceState::CopyDest,
                {"VirtualGeometrySurfaceStaging", RGImportedResourceClass::Persistent});
            if (!target.IsValid()) return Reject();
            graph.SetExportState(target, RHIResourceState::CopyDest);
            graph.AddPass<CopyData>(RVX_PASS_NAME, RenderGraphPassType::Copy, RenderGraphQueueAffinity::Graphics,
                [sources, target](RenderGraphBuilder& builder, CopyData& data)
                {
                    for (size_t i = 0; i < sources.size(); ++i)
                        data.sources[i] = builder.Read(sources[i], RHIResourceState::CopySource, RHIShaderStage::All);
                    data.target = builder.Write(target, MakeRGAccessDesc(RHIResourceState::CopyDest, RHIShaderStage::All));
                },
                [owner](const CopyData& data, RenderGraphPassContext& context)
                {
                    if (!owner->RecordCopy(data, context))
                        context.MarkExecutionFailed("Virtual geometry surface readback failed");
                });
            if (graph.GetRecordedPassCount() != before + 1 || graph.GetRecordedPassName(before) != RVX_PASS_NAME)
                return Reject();
            m_state = State::Registered;
            return true;
        }

        // The caller must verify graph execution, presentation and device idle.
        // A wrong identity or an unsuccessful attempt permanently closes this capture.
        [[nodiscard]] bool ResolveAfterIdle(uint64 frame, uint64 request, VirtualGeometrySurfaces& out)
        {
            out = {};
            const std::scoped_lock lock(m_mutex);
            if (m_state != State::Recorded || frame != m_identity.frameSequence ||
                request != m_identity.requestId || !ValidStaging())
                return Reject();

            m_state = State::Closed;
            const auto* bytes = static_cast<const uint8*>(m_staging->Map());
            if (!bytes) return false;
            struct Unmap
            {
                RHIBuffer* buffer;
                ~Unmap() { buffer->Unmap(); }
            } mapping{m_staging.Get()};

            auto result = m_identity;
            for (size_t i = 0; i < m_planes.size(); ++i)
            {
                const auto& plane = m_planes[i];
                Hash::SHA256Hasher hash;
                for (uint32 y = 0; y < result.height; ++y)
                    hash.Update(bytes + plane.offset + uint64{y} * plane.pitch, plane.rowBytes);
                result.digests[i] = hash.FinalizeDigest();
            }
            out = result;
            return true;
        }

    private:
        static constexpr char RVX_PASS_NAME[] = "VirtualGeometrySurfaceReadback";
        static constexpr std::array<RHIFormat, 6> RVX_FORMATS{
            RHIFormat::RGBA8_UNORM_SRGB, RHIFormat::RGBA8_UNORM, RHIFormat::RGBA16_FLOAT,
            RHIFormat::R32_UINT, RHIFormat::D32_FLOAT, RHIFormat::RG16_FLOAT};

        enum class State : uint8 { Empty, Registered, Recorded, Closed };

        struct Plane
        {
            uint64 offset = 0;
            uint32 pitch = 0;
            uint32 rowBytes = 0;
        };

        struct CopyData
        {
            std::array<RGTextureHandle, 6> sources{};
            RGBufferHandle target{};
        };

        static bool ValidUsage(size_t i, RHITextureUsage usage)
        {
            const auto role = RVX_FORMATS[i] == RHIFormat::D32_FLOAT
                ? RHITextureUsage::DepthStencil : RHITextureUsage::RenderTarget;
            return HasFlag(usage, role) && HasFlag(usage, RHITextureUsage::ShaderResource) &&
                   HasFlag(usage, RHITextureUsage::CopySrc);
        }

        bool ValidStaging() const
        {
            return m_staging && m_staging->GetSize() == m_totalBytes &&
                   m_staging->GetResourceInstanceId().IsValid() &&
                   m_staging->GetMemoryType() == RHIMemoryType::Readback &&
                   HasFlag(m_staging->GetUsage(), RHIBufferUsage::CopyDst);
        }

        bool Reject()
        {
            m_state = State::Closed;
            return false;
        }

        bool RecordCopy(const CopyData& data, RenderGraphPassContext& context)
        {
            const std::scoped_lock lock(m_mutex);
            auto* destination = context.GetBuffer(data.target);
            if (m_state != State::Registered || !ValidStaging() || destination != m_staging.Get() ||
                !context.RetainSubmissionResource(Ref<RefCounted>(m_staging)))
                return Reject();

            // Resolve every physical source before recording the first copy.
            std::array<RHITexture*, 6> textures{};
            for (size_t i = 0; i < textures.size(); ++i)
            {
                auto* texture = context.GetTexture(data.sources[i]);
                if (!texture || texture->GetFormat() != RVX_FORMATS[i] ||
                    texture->GetWidth() != m_identity.width || texture->GetHeight() != m_identity.height ||
                    texture->GetDimension() != RHITextureDimension::Texture2D || texture->GetDepth() != 1 ||
                    texture->GetMipLevels() != 1 || texture->GetArraySize() != 1 ||
                    texture->GetSampleCount() != RHISampleCount::Count1 || !ValidUsage(i, texture->GetUsage()))
                    return Reject();
                const auto id = texture->GetResourceInstanceId();
                if (!id.IsValid() || id == destination->GetResourceInstanceId()) return Reject();
                for (size_t j = 0; j < i; ++j)
                    if (textures[j]->GetResourceInstanceId() == id) return Reject();
                textures[i] = texture;
            }
            for (size_t i = 0; i < textures.size(); ++i)
            {
                RHIBufferTextureCopyDesc copy;
                copy.bufferOffset = m_planes[i].offset;
                copy.bufferRowPitch = m_planes[i].pitch;
                copy.bufferImageHeight = m_identity.height;
                copy.textureRegion = {0, 0, m_identity.width, m_identity.height};
                context.Commands().CopyTextureToBuffer(textures[i], destination, copy);
            }
            m_state = State::Recorded;
            return true;
        }

        std::mutex m_mutex;
        State m_state = State::Empty;
        VirtualGeometrySurfaces m_identity{};
        std::array<Plane, 6> m_planes{};
        uint64 m_totalBytes = 0;
        RHIBufferRef m_staging;
    };
}
