#pragma once

#include "Render/Graph/RenderGraph.h"
#include "Render/PostProcess/DisplayCapture.h"

#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <utility>

namespace RVX
{
    // One owner per selected graph. The caller verifies execution, submission,
    // presentation and GPU idle before resolving the matching color request.
    class DisplayReadback final : public std::enable_shared_from_this<DisplayReadback>
    {
    public:
        [[nodiscard]] bool AddReadback(RenderGraph& graph, IRHIDevice& device,
            RGTextureHandle hdr, RGBufferHandle candidate, RGTextureHandle tone,
            uint64 frame, uint64 request, uint64 exposureIdentity)
        {
            const std::scoped_lock lock(m_mutex);
            const auto owner = weak_from_this().lock();
            const auto backend = device.GetBackendType();
            if (!owner || m_state != State::Empty || !frame || !request || !exposureIdentity ||
                (backend != RHIBackendType::DX12 && backend != RHIBackendType::Vulkan) ||
                hdr.index == tone.index || !WholeColor(hdr) || !WholeColor(tone) ||
                !WholeExposure(candidate))
                return Reject();

            // The descriptor lookups also validate graph identity and generation.
            const auto* input = graph.GetTextureDesc(hdr);
            const auto* output = graph.GetTextureDesc(tone);
            const auto* state = graph.GetBufferDesc(candidate);
            if (!input || !output || !state || input->format != RHIFormat::RGBA16_FLOAT ||
                (output->format != RHIFormat::BGRA8_UNORM && output->format != RHIFormat::RGBA8_UNORM) ||
                !ValidTexture(*input, RHITextureUsage::ShaderResource) ||
                !ValidTexture(*output, RHITextureUsage::RenderTarget) ||
                !ValidExposure(state->size, state->stride, state->usage, state->memoryType) ||
                !MatchesTonePass(graph, hdr, candidate, tone))
                return Reject();

            m_frame = frame;
            m_request = request;
            m_exposureIdentity = exposureIdentity;
            m_format = output->format;
            RHIBufferDesc desc;
            desc.size = RVX_TOTAL_BYTES;
            desc.usage = RHIBufferUsage::CopyDst;
            desc.memoryType = RHIMemoryType::Readback;
            desc.debugName = "DisplayResponseStaging";
            m_staging = device.CreateBuffer(desc);
            if (!ValidStaging()) return Reject();
            const auto target = graph.ImportBuffer(m_staging, RHIResourceState::CopyDest,
                {"DisplayResponseStaging", RGImportedResourceClass::Persistent});
            if (!target.IsValid()) return Reject();
            graph.SetExportState(target, RHIResourceState::CopyDest);

            const size_t index = graph.GetRecordedPassCount();
            graph.AddPass<CopyData>(RVX_PASS_NAME, RenderGraphPassType::Copy, RenderGraphQueueAffinity::Graphics,
                [hdr, candidate, tone, target](RenderGraphBuilder& builder, CopyData& data)
                {
                    data.hdr = builder.Read(hdr, RHIResourceState::CopySource, RHIShaderStage::All);
                    data.tone = builder.Read(tone, RHIResourceState::CopySource, RHIShaderStage::All);
                    data.exposure = builder.Read(candidate, RHIResourceState::CopySource, RHIShaderStage::All);
                    data.target = builder.Write(target, MakeRGAccessDesc(RHIResourceState::CopyDest, RHIShaderStage::All));
                },
                [owner](const CopyData& data, RenderGraphPassContext& context)
                {
                    if (!owner->RecordCopy(data, context))
                        context.MarkExecutionFailed("Display response readback resource mismatch");
                });
            if (graph.GetRecordedPassCount() != index + 1 || graph.GetRecordedPassName(index) != RVX_PASS_NAME)
                return Reject();
            m_state = State::Registered;
            return true;
        }

        [[nodiscard]] bool ResolveAfterIdle(uint64 frame, uint64 request, RenderDisplayCapture& out)
        {
            out = {};
            const std::scoped_lock lock(m_mutex);
            if (m_state != State::Recorded || m_frame != frame || m_request != request || !ValidStaging())
                return Reject();
            m_state = State::Closed;
            const auto* data = static_cast<const uint8*>(m_staging->Map());
            if (!data) return false;
            struct Unmap
            {
                RHIBuffer* buffer;
                ~Unmap() { buffer->Unmap(); }
            } mapping{m_staging.Get()};

            RenderDisplayCapture result;
            static_assert(sizeof(result.exposureWords) == RVX_EXPOSURE_BYTES);
            std::memcpy(result.exposureWords.data(), data + RVX_STATE_OFFSET, RVX_EXPOSURE_BYTES);
            // ExposureAdaptation stores the candidate nonce as two raw uints
            // in TargetAndNonce.yz. Never compare or convert these as floats.
            const uint64 observed = uint64{result.exposureWords[5]} | (uint64{result.exposureWords[6]} << 32u);
            if (observed != m_exposureIdentity) return false;

            result.frameSequence = frame;
            result.requestId = request;
            result.exposureIdentity = observed;
            result.width = RVX_WIDTH;
            result.height = RVX_HEIGHT;
            result.outputFormat = m_format;
            try
            {
                result.hdrRGBA16F.assign(data, data + RVX_TONE_OFFSET);
                result.toneBytes.assign(data + RVX_TONE_OFFSET, data + RVX_STATE_OFFSET);
            }
            catch (const std::bad_alloc&)
            {
                return false;
            }
            out = std::move(result);
            return true;
        }

    private:
        static constexpr char RVX_PASS_NAME[] = "DisplayResponseReadback";
        static constexpr uint32 RVX_WIDTH = 2560, RVX_HEIGHT = 1440;
        static constexpr uint32 RVX_HDR_PITCH = RVX_WIDTH * 8u;
        static constexpr uint32 RVX_TONE_PITCH = RVX_WIDTH * 4u;
        static constexpr uint64 RVX_TONE_OFFSET = uint64{RVX_HDR_PITCH} * RVX_HEIGHT;
        static constexpr uint64 RVX_STATE_OFFSET = RVX_TONE_OFFSET + uint64{RVX_TONE_PITCH} * RVX_HEIGHT;
        static constexpr uint64 RVX_EXPOSURE_BYTES = 48;
        static constexpr uint64 RVX_TOTAL_BYTES = RVX_STATE_OFFSET + RVX_EXPOSURE_BYTES;
        // Both tight pitches and the second placed footprint already satisfy
        // DX12's alignment. Vulkan also receives exact row lengths in texels.
        static_assert(RVX_HDR_PITCH % 256u == 0 && RVX_TONE_PITCH % 256u == 0 && RVX_TONE_OFFSET % 512u == 0);

        enum class State : uint8 { Empty, Registered, Recorded, Closed };
        // Each caller already holds m_mutex. A rejected request cannot be
        // rebound. Preserve staging ownership through the submission lifetime.
        bool Reject() noexcept
        {
            m_state = State::Closed;
            return false;
        }

        struct CopyData
        {
            RGTextureHandle hdr{}, tone{};
            RGBufferHandle exposure{}, target{};
        };

        static bool WholeColor(RGTextureHandle h)
        {
            const auto& r = h.subresourceRange;
            return h.IsValid() && !r.baseMipLevel && !r.baseArrayLayer && r.aspect == RHITextureAspect::Color &&
                (r.mipLevelCount == 1 || r.mipLevelCount == RVX_ALL_MIPS) &&
                (r.arrayLayerCount == 1 || r.arrayLayerCount == RVX_ALL_LAYERS);
        }

        static bool WholeExposure(RGBufferHandle h)
        {
            return h.IsValid() && !h.rangeOffset && (h.rangeSize == RVX_WHOLE_SIZE || h.rangeSize == RVX_EXPOSURE_BYTES);
        }

        static bool ValidTexture(const RHITextureDesc& d, RHITextureUsage role)
        {
            return d.width == RVX_WIDTH && d.height == RVX_HEIGHT && d.depth == 1 &&
                d.dimension == RHITextureDimension::Texture2D && d.arraySize == 1 && d.mipLevels == 1 &&
                d.sampleCount == RHISampleCount::Count1 && HasFlag(d.usage, role) && HasFlag(d.usage, RHITextureUsage::CopySrc);
        }

        static bool ValidExposure(uint64 size, uint32 stride, RHIBufferUsage usage, RHIMemoryType memory)
        {
            return size == RVX_EXPOSURE_BYTES && stride == RVX_EXPOSURE_BYTES && memory == RHIMemoryType::Default &&
                HasFlag(usage, RHIBufferUsage::Structured) && HasFlag(usage, RHIBufferUsage::ShaderResource) &&
                HasFlag(usage, RHIBufferUsage::UnorderedAccess) && HasFlag(usage, RHIBufferUsage::CopySrc);
        }

        // Check the selected request against actual setup declarations. A
        // same-sized sibling HDR image or the previous exposure must not pass.
        static bool MatchesTonePass(const RenderGraph& graph, RGTextureHandle hdr,
                                    RGBufferHandle candidate, RGTextureHandle tone)
        {
            using Type = RenderGraph::DiagnosticResourceType;
            using Access = RenderGraph::DiagnosticAccessType;
            const auto diagnostics = graph.GetDiagnostics();
            const auto& passes = diagnostics.passes;
            if (passes.empty() || passes.back().name != "ToneMapping" ||
                passes.back().type != RenderGraphPassType::Graphics)
                return false;
            bool adapted = false;
            for (size_t i = 0; i + 1 < passes.size(); ++i)
            {
                const auto& pass = passes[i];
                if (pass.name == RVX_PASS_NAME || pass.name == "ToneMapping") return false;
                for (const auto& use : pass.usages)
                    if (use.type == Type::Buffer && use.resourceIndex == candidate.index && use.access != Access::Read)
                        adapted = pass.name == "ExposureAdaptation" && use.access == Access::Write;
            }
            bool input = false, output = false, state = false;
            for (const auto& use : passes.back().usages)
            {
                if (use.type == Type::Texture && use.resourceIndex == hdr.index && use.access == Access::Read)
                    input = true;
                if (use.type == Type::Texture && use.resourceIndex == tone.index && use.access == Access::Write)
                    output = true;
                if (use.type == Type::Buffer && use.resourceIndex == candidate.index && use.access == Access::Read)
                    state = true;
            }
            return adapted && input && output && state;
        }

        bool ValidStaging() const
        {
            return m_staging && m_staging->GetSize() == RVX_TOTAL_BYTES &&
                m_staging->GetMemoryType() == RHIMemoryType::Readback &&
                HasFlag(m_staging->GetUsage(), RHIBufferUsage::CopyDst) && m_staging->GetResourceInstanceId().IsValid();
        }

        static bool MatchesTexture(const RHITexture* texture, RHIFormat format, RHITextureUsage role)
        {
            return texture && texture->GetResourceInstanceId().IsValid() && texture->GetFormat() == format &&
                texture->GetDimension() == RHITextureDimension::Texture2D && texture->GetWidth() == RVX_WIDTH &&
                texture->GetHeight() == RVX_HEIGHT && texture->GetDepth() == 1 && texture->GetArraySize() == 1 &&
                texture->GetMipLevels() == 1 && texture->GetSampleCount() == RHISampleCount::Count1 &&
                HasFlag(texture->GetUsage(), role) && HasFlag(texture->GetUsage(), RHITextureUsage::CopySrc);
        }

        bool RecordCopy(const CopyData& data, RenderGraphPassContext& context)
        {
            const std::scoped_lock lock(m_mutex);
            auto* hdr = context.GetTexture(data.hdr);
            auto* tone = context.GetTexture(data.tone);
            auto* candidate = context.GetBuffer(data.exposure);
            auto* dst = context.GetBuffer(data.target);
            if (m_state != State::Registered || !ValidStaging() || dst != m_staging.Get() ||
                !MatchesTexture(hdr, RHIFormat::RGBA16_FLOAT, RHITextureUsage::ShaderResource) ||
                !MatchesTexture(tone, m_format, RHITextureUsage::RenderTarget) ||
                !candidate || candidate == dst || !candidate->GetResourceInstanceId().IsValid() ||
                !ValidExposure(candidate->GetSize(), candidate->GetStride(), candidate->GetUsage(), candidate->GetMemoryType()) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(m_staging)))
                return Reject();

            RHIBufferTextureCopyDesc region;
            region.bufferImageHeight = RVX_HEIGHT;
            region.textureRegion = {0, 0, RVX_WIDTH, RVX_HEIGHT};
            region.bufferRowPitch = RVX_HDR_PITCH;
            context.Commands().CopyTextureToBuffer(hdr, dst, region);
            region.bufferOffset = RVX_TONE_OFFSET;
            region.bufferRowPitch = RVX_TONE_PITCH;
            context.Commands().CopyTextureToBuffer(tone, dst, region);
            context.Commands().CopyBuffer(candidate, dst, 0, RVX_STATE_OFFSET, RVX_EXPOSURE_BYTES);
            m_state = State::Recorded;
            return true;
        }

        std::mutex m_mutex;
        State m_state = State::Empty;
        uint64 m_frame = 0, m_request = 0, m_exposureIdentity = 0;
        RHIFormat m_format = RHIFormat::Unknown;
        RHIBufferRef m_staging;
    };
}
