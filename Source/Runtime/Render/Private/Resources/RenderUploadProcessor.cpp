#include "Resources/RenderUploadProcessor.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Render/Material/MaterialGPUEncoding.h"
#include "RHI/RHIDevice.h"
#include "Runtime/RenderResourceStatusTable.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <type_traits>
#include <unordered_set>

namespace RVX
{
namespace
{
    constexpr uint64 AlignUp(uint64 value, uint64 alignment)
    {
        return (value + alignment - 1U) & ~(alignment - 1U);
    }

    bool IsCompletionSatisfied(GPUCompletionStatus status)
    {
        return status == GPUCompletionStatus::Completed ||
               status == GPUCompletionStatus::CompatibilityWaitIdle;
    }

    bool IsRequestHeaderValid(const ResourceUploadRequest& request)
    {
        return request.GetSchemaId() == RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_ID &&
               request.GetSchemaVersion() ==
                   GetResourceUploadRequestSchemaVersion(request.GetPayload()) &&
               request.GetSequence() != 0 && request.GetAssetId().IsValid() &&
               request.GetHandle().IsValid() &&
               request.GetKind() != RenderResourceKind::Invalid &&
               (request.GetOperation() ==
                    RenderResourceContentOperation::Create ||
                request.GetOperation() ==
                    RenderResourceContentOperation::Replace) &&
               (request.GetOperation() !=
                    RenderResourceContentOperation::Replace ||
                request.GetSourceRevision() != 0);
    }

    RHICommandQueueType GetUploadQueueType(const IRHIDevice* device)
    {
        if (!device)
        {
            return RHICommandQueueType::Graphics;
        }
        const RHICapabilities& capabilities = device->GetCapabilities();
        GPUQueueDomain copyDomain = GPUQueueDomain::Graphics;
        if (!TryGetGPUQueueDomain(capabilities.queueTopology,
                                  RHICommandQueueType::Copy,
                                  copyDomain) ||
            (copyDomain != GPUQueueDomain::Graphics &&
             !capabilities.supportsMultiQueueBatchSubmit))
        {
            return RHICommandQueueType::Graphics;
        }
        return RHICommandQueueType::Copy;
    }

    GPUQueueDomain GetPhysicalUploadDomain(const IRHIDevice* device)
    {
        GPUQueueDomain domain = GPUQueueDomain::Graphics;
        if (device)
        {
            TryGetGPUQueueDomain(
                device->GetCapabilities().queueTopology,
                GetUploadQueueType(device),
                domain);
        }
        return domain;
    }

    RHIAccessSnapshot MakeUploadFinalAccess(const IRHIDevice* device)
    {
        (void)device;
        return MakeRHIAccessSnapshot(
            RHIResourceState::Common,
            RHIShaderStage::All,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Valid);
    }

    bool RequiresUploadOwnershipAcquire(const IRHIDevice* device)
    {
        return GetPhysicalUploadDomain(device) != GPUQueueDomain::Graphics;
    }

    RHIBufferBarrier MakeUploadFinalBarrier(
        const IRHIDevice* device,
        RHIBuffer* buffer)
    {
        return MakeRHIBufferBarrier(
            buffer,
            MakeRHIAccessSnapshot(
                RHIResourceState::CopyDest,
                RHIShaderStage::All,
                GetPhysicalUploadDomain(device),
                RHIContentValidity::Valid),
            MakeUploadFinalAccess(device));
    }

    RHITextureBarrier MakeUploadFinalBarrier(
        const IRHIDevice* device,
        RHITexture* texture)
    {
        return MakeRHITextureBarrier(
            texture,
            MakeRHIAccessSnapshot(
                RHIResourceState::CopyDest,
                RHIShaderStage::All,
                GetPhysicalUploadDomain(device),
                RHIContentValidity::Valid),
            MakeUploadFinalAccess(device));
    }

    RHICommandContextRef RecordUploadAcquireContext(
        IRHIDevice* device,
        const UploadOwnershipTransfers& transfers)
    {
        if (!device || transfers.Empty())
        {
            return {};
        }
        RHICommandContextRef acquire =
            device->CreateCommandContext(RHICommandQueueType::Graphics);
        if (!acquire ||
            acquire->GetQueueType() != RHICommandQueueType::Graphics)
        {
            return {};
        }
        acquire->Begin();
        acquire->Barriers(transfers.bufferBarriers,
                          transfers.textureBarriers);
        acquire->End();
        return acquire;
    }

    struct PreparedTextureSlice
    {
        uint32 subresource = 0;
        uint32 width = 0;
        uint32 height = 0;
        uint32 depthSlice = 0;
        uint32 rowCount = 0;
        uint64 sourceOffset = 0;
        uint64 sourceRowPitch = 0;
        uint64 sourceTightRowPitch = 0;
        uint64 uploadOffset = 0;
        uint64 uploadRowPitch = 0;
        bool expandRGB8 = false;
    };
} // namespace

    struct RenderUploadProcessor::LegacyUploadState
    {
        struct PendingUpload
        {
            uint64 id = 0;
            uint64 stagingBytes = 0;
            GPUCompletionPoint completion;
            RHIStagingBufferRef stagingBuffer;
            RHICommandContextRef commandContext;
            RHICommandContextRef acquireCommandContext;
            bool submissionFailed = false;
        };

        struct TextureSubresourceUploadLayout
        {
            uint32 subresource = 0;
            uint32 width = 0;
            uint32 height = 0;
            uint32 rowCount = 0;
            uint64 sourceOffset = 0;
            uint64 sourceRowPitch = 0;
            uint64 sourceSize = 0;
            uint64 uploadOffset = 0;
            uint64 uploadRowPitch = 0;
            uint64 uploadSize = 0;
        };

        struct TextureFormatUploadBlock
        {
            uint32 width = 1;
            uint32 height = 1;
            uint32 bytes = 0;
        };

        static TextureFormatUploadBlock GetTextureFormatUploadBlock(
            RHIFormat format)
        {
            const uint32 bytes = GetFormatBytesPerPixel(format);
            if (bytes == 0)
            {
                return {};
            }
            return IsCompressedFormat(format)
                       ? TextureFormatUploadBlock{4, 4, bytes}
                       : TextureFormatUploadBlock{1, 1, bytes};
        }

        static bool IsSupportedTextureUploadFormat(RHIFormat format)
        {
            return format != RHIFormat::Unknown && !IsDepthFormat(format) &&
                   GetTextureFormatUploadBlock(format).bytes != 0;
        }

        RHICommandContextRef GetOrCreateBatchCommandContext()
        {
            if (batchCommandContext)
            {
                return batchCommandContext;
            }
            batchCommandContext =
                device->CreateCommandContext(GetUploadQueueType(device));
            if (batchCommandContext &&
                batchCommandContext->GetQueueType() ==
                    GetUploadQueueType(device))
            {
                batchCommandContext->Begin();
            }
            else
            {
                batchCommandContext.Reset();
            }
            return batchCommandContext;
        }

        uint64 TrackPending(RHIStagingBufferRef staging,
                            RHICommandContextRef context,
                            uint64 stagingBytes)
        {
            PendingUpload upload;
            upload.id = nextUploadId++;
            upload.stagingBytes = stagingBytes;
            upload.stagingBuffer = std::move(staging);
            upload.commandContext = std::move(context);
            pendingUploads.push_back(std::move(upload));
            ++stats.pendingUploadCount;
            stats.stagingBytesInFlight += stagingBytes;
            stats.peakStagingBytesInFlight =
                std::max(stats.peakStagingBytesInFlight,
                         stats.stagingBytesInFlight);
            return pendingUploads.back().id;
        }

        GPUUploadBufferResult MakeBufferFailure(
            GPUUploadFailureReason reason)
        {
            ++stats.failedUploadCount;
            if (const auto& logger = Log::GetCoreLogger())
            {
                logger->warn(
                    "RenderUploadProcessor legacy buffer upload failed: {}",
                    static_cast<uint32>(reason));
            }
            GPUUploadBufferResult result;
            result.failureReason = reason;
            return result;
        }

        GPUUploadTextureResult MakeTextureFailure(
            GPUUploadFailureReason reason)
        {
            ++stats.failedUploadCount;
            if (const auto& logger = Log::GetCoreLogger())
            {
                logger->warn(
                    "RenderUploadProcessor legacy texture upload failed: {}",
                    static_cast<uint32>(reason));
            }
            GPUUploadTextureResult result;
            result.failureReason = reason;
            return result;
        }

        GPUUploadBufferResult UploadBufferImmediate(
            const GPUUploadBufferDesc& desc,
            const void* data,
            uint64 dataSize)
        {
            RHIBufferDesc bufferDesc;
            bufferDesc.size = desc.size;
            bufferDesc.usage = desc.usage;
            bufferDesc.memoryType = RHIMemoryType::Upload;
            bufferDesc.stride = desc.stride;
            bufferDesc.debugName = desc.debugName;
            RHIBufferRef buffer = device->CreateBuffer(bufferDesc);
            if (!buffer)
            {
                return MakeBufferFailure(
                    GPUUploadFailureReason::CreateResourceFailed);
            }
            void* mapped = buffer->Map();
            if (mapped == nullptr)
            {
                return MakeBufferFailure(GPUUploadFailureReason::MapFailed);
            }
            std::memcpy(mapped, data, static_cast<size_t>(dataSize));
            if (!buffer->CommitMappedWrite())
            {
                return MakeBufferFailure(GPUUploadFailureReason::CopyFailed);
            }
            ++stats.bufferUploadCount;
            ++stats.immediateUploadCount;
            stats.uploadedBytes += dataSize;

            GPUUploadBufferResult result;
            result.resource = std::move(buffer);
            result.succeeded = true;
            result.mode = GPUUploadMode::ImmediateMapped;
            result.bytesUploaded = dataSize;
            result.finalAccess = MakeRHIAccessSnapshot(
                RHIResourceState::Common,
                RHIShaderStage::All,
                GPUQueueDomain::Graphics,
                RHIContentValidity::Valid);
            return result;
        }

        GPUUploadBufferResult TryUploadBufferStaged(
            const GPUUploadBufferDesc& desc,
            const void* data,
            uint64 dataSize)
        {
            if (device->GetBackendType() == RHIBackendType::DX11)
            {
                GPUUploadBufferResult result;
                result.failureReason = GPUUploadFailureReason::Unsupported;
                return result;
            }
            RHICommandContextRef context = GetOrCreateBatchCommandContext();
            if (!context)
            {
                GPUUploadBufferResult result;
                result.failureReason = GPUUploadFailureReason::Unsupported;
                return result;
            }
            RHIStagingBufferDesc stagingDesc;
            stagingDesc.size = dataSize;
            stagingDesc.debugName = desc.debugName;
            RHIStagingBufferRef staging =
                device->CreateStagingBuffer(stagingDesc);
            if (!staging)
            {
                GPUUploadBufferResult result;
                result.failureReason = GPUUploadFailureReason::Unsupported;
                return result;
            }

            RHIBufferDesc bufferDesc;
            bufferDesc.size = desc.size;
            bufferDesc.usage = desc.usage | RHIBufferUsage::CopyDst;
            bufferDesc.memoryType = RHIMemoryType::Default;
            bufferDesc.stride = desc.stride;
            bufferDesc.debugName = desc.debugName;
            RHIBufferRef buffer = device->CreateBuffer(bufferDesc);
            if (!buffer)
            {
                return MakeBufferFailure(
                    GPUUploadFailureReason::CreateResourceFailed);
            }
            void* mapped = staging->Map(0, dataSize);
            if (mapped == nullptr)
            {
                GPUUploadBufferResult result;
                result.failureReason = GPUUploadFailureReason::Unsupported;
                return result;
            }
            std::memcpy(mapped, data, static_cast<size_t>(dataSize));
            if (!staging->CommitMappedWrite())
            {
                return MakeBufferFailure(GPUUploadFailureReason::CopyFailed);
            }
            context->CopyBuffer(staging->GetBuffer(),
                                buffer.Get(),
                                0,
                                0,
                                dataSize);
            const RHIBufferBarrier finalBarrier =
                MakeUploadFinalBarrier(device, buffer.Get());
            context->BufferBarrier(finalBarrier);
            if (RequiresUploadOwnershipAcquire(device))
            {
                batchOwnershipTransfers.bufferBarriers.push_back(finalBarrier);
            }
            batchCommandContextDirty = true;
            ++stats.bufferUploadCount;
            ++stats.stagedUploadCount;
            stats.uploadedBytes += dataSize;

            GPUUploadBufferResult result;
            result.resource = std::move(buffer);
            result.succeeded = true;
            result.mode = GPUUploadMode::StagedCopy;
            result.bytesUploaded = dataSize;
            result.finalAccess = MakeUploadFinalAccess(device);
            result.uploadId = TrackPending(std::move(staging),
                                           context,
                                           dataSize);
            result.isPending = true;
            return result;
        }

        GPUUploadBufferResult UploadBufferWithResult(
            const GPUUploadBufferDesc& desc,
            const void* data,
            uint64 dataSize)
        {
            if (device == nullptr)
            {
                return MakeBufferFailure(GPUUploadFailureReason::InvalidDevice);
            }
            if (desc.size == 0 || dataSize > desc.size)
            {
                return MakeBufferFailure(
                    GPUUploadFailureReason::InvalidDescription);
            }
            if (data == nullptr || dataSize == 0)
            {
                return MakeBufferFailure(GPUUploadFailureReason::InvalidData);
            }
            GPUUploadBufferResult staged =
                TryUploadBufferStaged(desc, data, dataSize);
            if (staged.succeeded ||
                staged.failureReason != GPUUploadFailureReason::Unsupported)
            {
                return staged;
            }
            return UploadBufferImmediate(desc, data, dataSize);
        }

        GPUUploadTextureResult TryUploadTextureStaged(
            const GPUUploadTextureDesc& desc,
            const void* data)
        {
            const bool compressed =
                IsCompressedFormat(desc.textureDesc.format);
            const bool tightRows =
                compressed && device->GetBackendType() == RHIBackendType::OpenGL;
            const TextureFormatUploadBlock block =
                GetTextureFormatUploadBlock(desc.textureDesc.format);
            if ((desc.textureDesc.dimension !=
                     RHITextureDimension::Texture2D &&
                 desc.textureDesc.dimension !=
                     RHITextureDimension::TextureCube) ||
                block.bytes == 0)
            {
                GPUUploadTextureResult result;
                result.failureReason = GPUUploadFailureReason::Unsupported;
                return result;
            }

            const uint32 layerCount =
                GetTexturePhysicalLayerCount(desc.textureDesc);
            const uint32 mipLevels =
                std::max(1U, desc.textureDesc.mipLevels);
            std::vector<TextureSubresourceUploadLayout> layouts;
            layouts.reserve(layerCount * mipLevels);
            uint64 sourceSize = 0;
            uint64 uploadSize = 0;
            for (uint32 layer = 0; layer < layerCount; ++layer)
            {
                for (uint32 mip = 0; mip < mipLevels; ++mip)
                {
                    const uint32 width =
                        std::max(1U, desc.textureDesc.width >> mip);
                    const uint32 height =
                        std::max(1U, desc.textureDesc.height >> mip);
                    const uint32 rowBlocks =
                        (width + block.width - 1U) / block.width;
                    const uint32 rows =
                        (height + block.height - 1U) / block.height;
                    const uint64 sourceRowPitch =
                        static_cast<uint64>(rowBlocks) * block.bytes;
                    const uint64 uploadRowPitch =
                        tightRows ? sourceRowPitch
                                  : AlignUp(sourceRowPitch, 256);
                    const uint64 sourceBytes = sourceRowPitch * rows;
                    const uint64 uploadBytes = uploadRowPitch * rows;
                    const uint64 uploadOffset =
                        tightRows ? uploadSize : AlignUp(uploadSize, 512);
                    if (sourceBytes >
                            std::numeric_limits<uint64>::max() - sourceSize ||
                        uploadBytes >
                            std::numeric_limits<uint64>::max() - uploadOffset)
                    {
                        GPUUploadTextureResult result;
                        result.failureReason =
                            GPUUploadFailureReason::Unsupported;
                        return result;
                    }
                    layouts.push_back(TextureSubresourceUploadLayout{
                        EncodeTextureSubresource(mip, layer, mipLevels),
                        width,
                        height,
                        rows,
                        sourceSize,
                        sourceRowPitch,
                        sourceBytes,
                        uploadOffset,
                        uploadRowPitch,
                        uploadBytes});
                    sourceSize += sourceBytes;
                    uploadSize = uploadOffset + uploadBytes;
                }
            }
            if (desc.dataSize < sourceSize)
            {
                GPUUploadTextureResult result;
                result.failureReason = GPUUploadFailureReason::Unsupported;
                return result;
            }

            RHICommandContextRef context = GetOrCreateBatchCommandContext();
            if (!context)
            {
                GPUUploadTextureResult result;
                result.failureReason = GPUUploadFailureReason::Unsupported;
                return result;
            }
            RHIStagingBufferDesc stagingDesc;
            stagingDesc.size = uploadSize;
            stagingDesc.debugName = desc.textureDesc.debugName;
            RHIStagingBufferRef staging =
                device->CreateStagingBuffer(stagingDesc);
            if (!staging)
            {
                GPUUploadTextureResult result;
                result.failureReason = GPUUploadFailureReason::Unsupported;
                return result;
            }
            RHITextureDesc textureDesc = desc.textureDesc;
            textureDesc.usage =
                textureDesc.usage | RHITextureUsage::CopyDst;
            RHITextureRef texture = device->CreateTexture(textureDesc);
            if (!texture)
            {
                return MakeTextureFailure(
                    GPUUploadFailureReason::CreateResourceFailed);
            }
            void* mapped = staging->Map(0, uploadSize);
            if (mapped == nullptr)
            {
                GPUUploadTextureResult result;
                result.failureReason = GPUUploadFailureReason::Unsupported;
                return result;
            }
            auto* destination = static_cast<uint8*>(mapped);
            const auto* source = static_cast<const uint8*>(data);
            for (const TextureSubresourceUploadLayout& layout : layouts)
            {
                for (uint32 row = 0; row < layout.rowCount; ++row)
                {
                    std::memcpy(
                        destination + layout.uploadOffset +
                            row * layout.uploadRowPitch,
                        source + layout.sourceOffset +
                            row * layout.sourceRowPitch,
                        static_cast<size_t>(layout.sourceRowPitch));
                }
            }
            if (!staging->CommitMappedWrite())
            {
                return MakeTextureFailure(GPUUploadFailureReason::CopyFailed);
            }
            context->TextureBarrier(texture.Get(),
                                    RHIResourceState::Undefined,
                                    RHIResourceState::CopyDest);
            for (const TextureSubresourceUploadLayout& layout : layouts)
            {
                RHIBufferTextureCopyDesc copy;
                copy.bufferOffset = layout.uploadOffset;
                copy.bufferRowPitch =
                    static_cast<uint32>(layout.uploadRowPitch);
                copy.bufferImageHeight = layout.rowCount;
                copy.textureSubresource = layout.subresource;
                copy.textureRegion =
                    {0, 0, layout.width, layout.height};
                context->CopyBufferToTexture(staging->GetBuffer(),
                                             texture.Get(),
                                             copy);
            }
            const RHITextureBarrier finalBarrier =
                MakeUploadFinalBarrier(device, texture.Get());
            context->TextureBarrier(finalBarrier);
            if (RequiresUploadOwnershipAcquire(device))
            {
                batchOwnershipTransfers.textureBarriers.push_back(finalBarrier);
            }
            batchCommandContextDirty = true;
            ++stats.textureUploadCount;
            ++stats.stagedUploadCount;
            stats.uploadedBytes += sourceSize;

            GPUUploadTextureResult result;
            result.resource = std::move(texture);
            result.succeeded = true;
            result.mode = GPUUploadMode::StagedCopy;
            result.bytesUploaded = sourceSize;
            result.finalAccess = MakeUploadFinalAccess(device);
            result.uploadId = TrackPending(std::move(staging),
                                           context,
                                           uploadSize);
            result.isPending = true;
            return result;
        }

        GPUUploadTextureResult UploadTextureWithResult(
            const GPUUploadTextureDesc& desc,
            const void* data)
        {
            if (device == nullptr)
            {
                return MakeTextureFailure(GPUUploadFailureReason::InvalidDevice);
            }
            if (desc.textureDesc.width == 0 ||
                desc.textureDesc.height == 0 ||
                desc.textureDesc.depth == 0 ||
                desc.textureDesc.mipLevels == 0 ||
                desc.textureDesc.arraySize == 0)
            {
                return MakeTextureFailure(
                    GPUUploadFailureReason::InvalidDescription);
            }
            if (data == nullptr || desc.dataSize == 0)
            {
                return MakeTextureFailure(GPUUploadFailureReason::InvalidData);
            }
            if (!IsSupportedTextureUploadFormat(desc.textureDesc.format))
            {
                return MakeTextureFailure(GPUUploadFailureReason::Unsupported);
            }
            GPUUploadTextureResult result =
                TryUploadTextureStaged(desc, data);
            if (result.succeeded ||
                result.failureReason != GPUUploadFailureReason::Unsupported)
            {
                return result;
            }
            return MakeTextureFailure(GPUUploadFailureReason::Unsupported);
        }

        void FlushBatch()
        {
            if (device == nullptr || tracker == nullptr ||
                !batchCommandContext || !batchCommandContextDirty)
            {
                return;
            }
            RHICommandContextRef submitted = batchCommandContext;
            submitted->End();
            RHICommandContextRef acquire;
            GPUCompletionPoint point;
            if (!batchOwnershipTransfers.Empty())
            {
                acquire = RecordUploadAcquireContext(
                    device, batchOwnershipTransfers);
                if (acquire)
                {
                    std::array<RHICommandContext*, 2> contexts = {
                        submitted.Get(), acquire.Get()};
                    point = tracker->Submit(
                        contexts, GPUQueueDomain::Graphics);
                }
            }
            else
            {
                point = tracker->Submit(submitted.Get());
            }
            for (PendingUpload& upload : pendingUploads)
            {
                if (upload.commandContext.Get() != submitted.Get() ||
                    upload.completion.value != 0)
                {
                    continue;
                }
                if (point.value == 0)
                {
                    upload.submissionFailed = true;
                }
                else
                {
                    upload.completion = point;
                    upload.acquireCommandContext = acquire;
                }
            }
            batchCommandContext.Reset();
            batchCommandContextDirty = false;
            batchOwnershipTransfers = {};
        }

        uint32 ProcessCompleted()
        {
            uint32 completedCount = 0;
            auto upload = pendingUploads.begin();
            while (upload != pendingUploads.end())
            {
                if (upload->completion.value == 0 &&
                    !upload->submissionFailed)
                {
                    ++upload;
                    continue;
                }
                const GPUCompletionStatus completionStatus =
                    upload->submissionFailed
                        ? GPUCompletionStatus::Lost
                        : tracker->Query(upload->completion);
                if (completionStatus == GPUCompletionStatus::Pending)
                {
                    ++upload;
                    continue;
                }
                const bool abandoned = abandonedUploads.erase(upload->id) != 0;
                if (!abandoned)
                {
                    completedUploads.insert(upload->id);
                }
                if (completionStatus == GPUCompletionStatus::Lost)
                {
                    ++stats.failedUploadCount;
                }
                ++stats.completedUploadCount;
                --stats.pendingUploadCount;
                stats.stagingBytesInFlight -= upload->stagingBytes;
                ++completedCount;
                upload = pendingUploads.erase(upload);
            }
            return completedCount;
        }

        uint32 FlushAndWait()
        {
            FlushBatch();
            for (PendingUpload& upload : pendingUploads)
            {
                if (upload.completion.value != 0)
                {
                    static_cast<void>(tracker->Wait(upload.completion));
                }
            }
            return ProcessCompleted();
        }

        IRHIDevice* device = nullptr;
        RenderSubmissionTracker* tracker = nullptr;
        GPUUploadStats stats;
        std::vector<PendingUpload> pendingUploads;
        std::unordered_set<uint64> completedUploads;
        std::unordered_set<uint64> abandonedUploads;
        RHICommandContextRef batchCommandContext;
        UploadOwnershipTransfers batchOwnershipTransfers;
        bool batchCommandContextDirty = false;
        uint64 nextUploadId = 1;
    };

    RenderUploadProcessor::RenderUploadProcessor() = default;

    RenderUploadProcessor::~RenderUploadProcessor()
    {
        Shutdown();
        ShutdownLegacy();
    }

    bool RenderUploadProcessor::InitializeLegacy(
        IRHIDevice* device,
        RenderSubmissionTracker* submissionTracker)
    {
        ShutdownLegacy();
        if (device == nullptr || submissionTracker == nullptr ||
            submissionTracker->GetTopology().completionMode ==
                RHIQueueCompletionMode::None)
        {
            return false;
        }
        m_legacy = std::make_unique<LegacyUploadState>();
        m_legacy->device = device;
        m_legacy->tracker = submissionTracker;
        return true;
    }

    void RenderUploadProcessor::ShutdownLegacy()
    {
        if (!m_legacy)
        {
            return;
        }
        m_legacy->FlushAndWait();
        m_legacy.reset();
    }

    bool RenderUploadProcessor::IsLegacyInitialized() const
    {
        return m_legacy != nullptr && m_legacy->device != nullptr;
    }

    RHIBufferRef RenderUploadProcessor::UploadLegacyBufferData(
        const GPUUploadBufferDesc& desc,
        const void* data,
        uint64 dataSize)
    {
        return UploadLegacyBufferDataWithResult(desc, data, dataSize).resource;
    }

    RHITextureRef RenderUploadProcessor::UploadLegacyTextureData(
        const GPUUploadTextureDesc& desc,
        const void* data)
    {
        return UploadLegacyTextureDataWithResult(desc, data).resource;
    }

    GPUUploadBufferResult
        RenderUploadProcessor::UploadLegacyBufferDataWithResult(
            const GPUUploadBufferDesc& desc,
            const void* data,
            uint64 dataSize)
    {
        return m_legacy
                   ? m_legacy->UploadBufferWithResult(desc, data, dataSize)
                   : GPUUploadBufferResult{};
    }

    GPUUploadTextureResult
        RenderUploadProcessor::UploadLegacyTextureDataWithResult(
            const GPUUploadTextureDesc& desc,
            const void* data)
    {
        return m_legacy
                   ? m_legacy->UploadTextureWithResult(desc, data)
                   : GPUUploadTextureResult{};
    }

    void RenderUploadProcessor::FlushLegacyBatchUploads()
    {
        if (m_legacy)
        {
            m_legacy->FlushBatch();
        }
    }

    uint32 RenderUploadProcessor::FlushAndWaitForLegacyUploads()
    {
        return m_legacy ? m_legacy->FlushAndWait() : 0;
    }

    uint32 RenderUploadProcessor::ProcessCompletedLegacyUploads()
    {
        return m_legacy ? m_legacy->ProcessCompleted() : 0;
    }

    bool RenderUploadProcessor::IsLegacyUploadPending(uint64 uploadId) const
    {
        return m_legacy && std::any_of(
            m_legacy->pendingUploads.begin(),
            m_legacy->pendingUploads.end(),
            [uploadId](const LegacyUploadState::PendingUpload& upload)
            {
                return upload.id == uploadId;
            });
    }

    bool RenderUploadProcessor::IsLegacyUploadComplete(uint64 uploadId) const
    {
        return uploadId == 0 ||
               (m_legacy &&
                m_legacy->completedUploads.find(uploadId) !=
                    m_legacy->completedUploads.end());
    }

    void RenderUploadProcessor::ForgetCompletedLegacyUpload(uint64 uploadId)
    {
        if (m_legacy && uploadId != 0)
        {
            m_legacy->completedUploads.erase(uploadId);
        }
    }

    void RenderUploadProcessor::AbandonLegacyUpload(uint64 uploadId)
    {
        if (!m_legacy || uploadId == 0)
        {
            return;
        }
        m_legacy->completedUploads.erase(uploadId);
        if (IsLegacyUploadPending(uploadId))
        {
            m_legacy->abandonedUploads.insert(uploadId);
        }
        else
        {
            m_legacy->abandonedUploads.erase(uploadId);
        }
    }

    const GPUUploadStats& RenderUploadProcessor::GetLegacyStats() const
    {
        static const GPUUploadStats empty;
        return m_legacy ? m_legacy->stats : empty;
    }

    void RenderUploadProcessor::ResetLegacyStats()
    {
        if (m_legacy)
        {
            m_legacy->stats = {};
        }
    }

    bool RenderUploadProcessor::Initialize(
        IRHIDevice* device,
        RenderResourceStatusTable* statusTable,
        RenderResourceRegistry* registry,
        RenderSubmissionTracker* submissionTracker)
    {
        Shutdown();
        if (device == nullptr || statusTable == nullptr || registry == nullptr ||
            submissionTracker == nullptr)
        {
            return false;
        }
        m_device = device;
        m_statusTable = statusTable;
        m_registry = registry;
        m_submissionTracker = submissionTracker;
        m_failedRetirement = {};
        return true;
    }

    void RenderUploadProcessor::Shutdown()
    {
        if (m_submissionTracker != nullptr)
        {
            while (!m_inFlight.empty())
            {
                const GPUCompletionStatus status =
                    m_submissionTracker->Wait(m_inFlight.back().completion);
                if (!HasRetirementFailure())
                    CompleteInFlight(m_inFlight.size() - 1U, status);
                // A failed transfer leaves the original entry intact. Drain
                // its GPU work without retrying publication during teardown.
                if (HasRetirementFailure())
                    m_inFlight.pop_back();
            }
            while (!m_pendingReleases.empty())
            {
                const GPUCompletionStatus status =
                    m_submissionTracker->Wait(
                        m_pendingReleases.back().completion);
                if (!HasRetirementFailure())
                    CompleteRelease(m_pendingReleases.size() - 1U, status);
                if (HasRetirementFailure())
                    m_pendingReleases.pop_back();
            }
        }
        m_inFlight.clear();
        m_pendingReleases.clear();
        m_failedRequest.reset();
        m_workBudget.reset();
        m_stats = {};
        m_submissionTracker = nullptr;
        m_registry = nullptr;
        m_statusTable = nullptr;
        m_device = nullptr;
    }

    void RenderUploadProcessor::ShutdownDeviceLost()
    {
        while (!m_inFlight.empty() && !HasRetirementFailure())
        {
            CompleteInFlight(m_inFlight.size() - 1U,
                             GPUCompletionStatus::Lost);
        }
        while (!m_pendingReleases.empty() && !HasRetirementFailure())
        {
            CompleteRelease(m_pendingReleases.size() - 1U,
                            GPUCompletionStatus::Lost);
        }
        m_inFlight.clear();
        m_pendingReleases.clear();
        m_failedRequest.reset();
        m_workBudget.reset();
        m_stats = {};
        m_submissionTracker = nullptr;
        m_registry = nullptr;
        m_statusTable = nullptr;
        m_device = nullptr;
    }

    void RenderUploadProcessor::SetWorkBudget(std::shared_ptr<RenderWorkBudget> budget) noexcept
    {
        m_workBudget = std::move(budget);
    }

    RenderUploadAdmission RenderUploadProcessor::PrepareUpload(const ResourceUploadRequest& request)
    {
        RenderUploadAdmission admission;
        if (HasRetirementFailure())
        {
            admission.result = RenderBudgetResult::Invalid;
            return admission;
        }
        if (!m_workBudget)
            return admission;

        admission.requestIdentity = &request;
        admission.budgetIdentity = m_workBudget.get();
        admission.sequence = request.GetSequence();
        admission.handle = request.GetHandle();
        admission.sourceRevision = request.GetSourceRevision();
        admission.result = RenderBudgetResult::Invalid;
        if (!m_device || !m_registry || !m_statusTable || !IsRequestHeaderValid(request))
            return admission;
        const auto status = m_statusTable->Query(admission.handle);
        const bool replacing = request.GetOperation() == RenderResourceContentOperation::Replace;
        if (status.code != RenderResourceStatusCode::Current ||
            status.state != (replacing ? RenderResourcePublicState::ReplacementQueued
                                       : RenderResourcePublicState::UploadQueued))
        {
            admission.result = RenderBudgetResult::Stale;
            return admission;
        }

        // Reserve the destination and the temporary copy separately. The old
        // generation must stay live throughout a replacement, even at zero
        // unrelated load. A request larger than that headroom cannot retry.
        try
        {
            const auto snapshot = m_workBudget->GetSnapshot();
            if (!ValidateDependencies(request) || !MeasureUpload(request, admission))
                return admission;
            uint64 available = snapshot.limits.device;
            const auto fits = [&](uint64 bytes)
            {
                if (bytes > available)
                    return false;
                available -= bytes;
                return true;
            };
            // ResourceUploadRequest::Create guarantees distinct, non-self
            // dependencies. Multiple material slots can bind the same texture.
            // Only the dependencies required by ValidateDependencies and the
            // prior target must coexist. Other live work may free its charge.
            if (admission.stagingBytes > snapshot.limits.staging ||
                !fits(admission.deviceBytes) || !fits(admission.stagingBytes) ||
                (replacing && !fits(m_registry->GetCommittedDeviceBytes(admission.handle))) ||
                !std::all_of(request.GetDependencies().begin(), request.GetDependencies().end(),
                             [&](RenderResourceHandle dependency)
                             {
                                 return fits(m_registry->GetCommittedDeviceBytes(dependency));
                             }))
            {
                admission.result = RenderBudgetResult::TooLarge;
                return admission;
            }
            const auto kind = request.GetKind() == RenderResourceKind::Mesh
                ? RenderWorkClass::Geometry : RenderWorkClass::Texture;
            auto device = std::make_shared<RenderWorkLease>();
            admission.result = m_workBudget->TryAcquire(kind, {.resident = admission.deviceBytes}, *device);
            if (admission.result != RenderBudgetResult::Accepted)
                return admission;
            RenderWorkLease staging;
            admission.result = m_workBudget->TryAcquire(kind, {.staging = admission.stagingBytes}, staging);
            if (admission.result != RenderBudgetResult::Accepted)
                return admission;
            if (m_workBudget->GetSnapshot().epoch != snapshot.epoch)
            {
                admission.result = RenderBudgetResult::Stale;
                return admission;
            }
            admission.device = std::move(device);
            admission.staging = std::move(staging);
        }
        catch (...)
        {
            admission.result = RenderBudgetResult::Invalid;
        }
        return admission;
    }

    RenderUploadProcessCode RenderUploadProcessor::ProcessUpload(ResourceUploadRequestRef request)
    {
        // Legacy callers have already dequeued. Only the owner pump may defer
        // a Busy admission while keeping the request at the head of the FIFO.
        auto admission = request && m_workBudget ? PrepareUpload(*request) : RenderUploadAdmission{};
        return ProcessBudgetedUpload(std::move(request), std::move(admission));
    }

    RenderUploadProcessCode RenderUploadProcessor::ProcessBudgetedUpload(
        ResourceUploadRequestRef request, RenderUploadAdmission admission)
    {
        if (HasRetirementFailure())
            return RenderUploadProcessCode::RetirementFailed;
        if (m_device == nullptr || m_statusTable == nullptr ||
            m_registry == nullptr || m_submissionTracker == nullptr ||
            request == nullptr || !IsRequestHeaderValid(*request))
        {
            request.reset();
            return RenderUploadProcessCode::InvalidRequest;
        }

        const RenderResourceHandle handle = request->GetHandle();
        const bool replacement = request->GetOperation() ==
                                 RenderResourceContentOperation::Replace;
        const RenderResourcePublicState queuedState = replacement
            ? RenderResourcePublicState::ReplacementQueued
            : RenderResourcePublicState::UploadQueued;
        const RenderResourcePublicState uploadingState = replacement
            ? RenderResourcePublicState::Replacing
            : RenderResourcePublicState::Uploading;
        const RenderResourceStatus queuedStatus = m_statusTable->Query(handle);
        if (queuedStatus.code != RenderResourceStatusCode::Current ||
            queuedStatus.state != queuedState ||
            !m_statusTable->CompareExchange(
                handle,
                PackedRenderResourceStatus{handle.generation,
                                           queuedState,
                                           queuedStatus.failure},
                PackedRenderResourceStatus{handle.generation,
                                           uploadingState,
                                           RenderResourceFailureCode::None},
                RenderStatusWriter::Render))
        {
            request.reset();
            return RenderUploadProcessCode::StaleState;
        }

        if (!ValidateDependencies(*request))
        {
            return FailBeforeSubmission(
                request,
                RenderResourceFailureCode::DependencyUnavailable,
                RenderUploadProcessCode::DependencyUnavailable);
        }
        if (admission.result != RenderBudgetResult::Accepted ||
            admission.budgetIdentity != m_workBudget.get() ||
            (m_workBudget && (admission.requestIdentity != request.get() ||
                              admission.sequence != request->GetSequence() || admission.handle != handle ||
                              admission.sourceRevision != request->GetSourceRevision() ||
                              !admission.device || !admission.deviceBytes || !admission.stagingBytes ||
                              admission.device->GetBytes() != RenderWorkBytes{.resident = admission.deviceBytes} ||
                              admission.staging.GetBytes() != RenderWorkBytes{.staging = admission.stagingBytes})))
        {
            return FailBeforeSubmission(request, RenderResourceFailureCode::BudgetExceeded,
                                        RenderUploadProcessCode::BudgetExceeded);
        }
        return RecordUpload(request, admission);
    }

    RenderUploadProcessCode RenderUploadProcessor::RecordUpload(
        ResourceUploadRequestRef& request, RenderUploadAdmission& admission)
    try
    {
        const auto handle = request->GetHandle();
        // Once submitted, all owners must move into the in-flight list without
        // allocation, including on the failure path of a later publication.
        static_assert(std::is_nothrow_move_constructible_v<InFlightUpload>);
        if (m_inFlight.size() == m_inFlight.capacity())
        {
            const auto size = m_inFlight.size();
            const auto growth = (std::min)(m_inFlight.max_size() - size, size / 2 + 1);
            if (growth == 0)
                return FailBeforeSubmission(request, RenderResourceFailureCode::ResourceCreationFailed,
                                            RenderUploadProcessCode::ResourceCreationFailed);
            m_inFlight.reserve(size + growth);
        }
        if (!m_registry->BeginPending(handle,
                                      request->GetKind(),
                                      request->GetDependencies(),
                                      request->GetAssetId(),
                                      request->GetOperation(),
                                      request->GetSourceRevision()))
        {
            return FailBeforeSubmission(
                request,
                RenderResourceFailureCode::RuntimeFailure,
                RenderUploadProcessCode::ResourceCreationFailed);
        }
        if (m_workBudget && !m_registry->SetPendingDeviceLease(handle, std::move(admission.device)))
            return FailBeforeSubmission(request, RenderResourceFailureCode::BudgetExceeded,
                                        RenderUploadProcessCode::BudgetExceeded);

        RHICommandContextRef context =
            m_device->CreateCommandContext(GetUploadQueueType(m_device));
        if (!context ||
            context->GetQueueType() != GetUploadQueueType(m_device))
        {
            return FailBeforeSubmission(
                request,
                RenderResourceFailureCode::ResourceCreationFailed,
                RenderUploadProcessCode::ResourceCreationFailed);
        }

        std::vector<RHIStagingBufferRef> stagingBuffers;
        UploadOwnershipTransfers ownershipTransfers;
        context->Begin();
        bool built = false;
        switch (request->GetKind())
        {
            case RenderResourceKind::Mesh:
                if (const auto* payload =
                        std::get_if<MeshUploadPayload>(&request->GetPayload()))
                {
                    built = BuildMesh(handle,
                                      *payload,
                                      *context,
                                      stagingBuffers,
                                      ownershipTransfers);
                }
                break;
            case RenderResourceKind::Texture:
                if (const auto* payload =
                        std::get_if<TextureUploadPayload>(&request->GetPayload()))
                {
                    built = BuildTexture(handle,
                                         *payload,
                                         *context,
                                         stagingBuffers,
                                         ownershipTransfers);
                }
                break;
            case RenderResourceKind::Material:
                if (const auto* payload =
                        std::get_if<MaterialUploadPayload>(&request->GetPayload()))
                {
                    built = BuildMaterial(handle,
                                          *payload,
                                          *context,
                                          stagingBuffers,
                                          ownershipTransfers);
                }
                break;
            case RenderResourceKind::Invalid:
            default:
                break;
        }
        if (!built)
        {
            return FailBeforeSubmission(
                request,
                RenderResourceFailureCode::ResourceCreationFailed,
                RenderUploadProcessCode::ResourceCreationFailed);
        }

        context->End();
        if (m_workBudget)
        {
            uint64 actual = 0;
            for (const auto& staging : stagingBuffers)
            {
                const uint64 size = staging ? staging->GetSize() : 0;
                if (!size || size > (std::numeric_limits<uint64>::max)() - actual)
                    return FailBeforeSubmission(request, RenderResourceFailureCode::BudgetExceeded,
                                                RenderUploadProcessCode::BudgetExceeded);
                actual += size;
            }
            if (actual < admission.stagingBytes ||
                admission.staging.TryResize({.staging = actual}) != RenderBudgetResult::Accepted)
                return FailBeforeSubmission(request, RenderResourceFailureCode::BudgetExceeded,
                                            RenderUploadProcessCode::BudgetExceeded);
        }
        RHICommandContextRef acquireContext;
        GPUCompletionPoint point;
        if (!ownershipTransfers.Empty())
        {
            acquireContext = RecordUploadAcquireContext(
                m_device, ownershipTransfers);
            if (!acquireContext)
            {
                return FailBeforeSubmission(
                    request,
                    RenderResourceFailureCode::UploadSubmissionFailed,
                    RenderUploadProcessCode::SubmissionFailed);
            }
            std::array<RHICommandContext*, 2> contexts = {
                context.Get(), acquireContext.Get()};
            point = m_submissionTracker->Submit(
                contexts, GPUQueueDomain::Graphics);
        }
        else
        {
            point = m_submissionTracker->Submit(context.Get());
        }
        GPUCompletionToken completion;
        if (point.value == 0 || !InsertGPUCompletionPoint(completion, point) ||
            !m_registry->SetPendingCompletion(handle, completion))
        {
            if (point.value)
                static_cast<void>(m_submissionTracker->Wait(point));
            return FailBeforeSubmission(
                request,
                RenderResourceFailureCode::UploadSubmissionFailed,
                RenderUploadProcessCode::SubmissionFailed);
        }

        InFlightUpload inFlight;
        inFlight.stagingLease = std::move(admission.staging);
        inFlight.handle = handle;
        inFlight.request = std::move(request);
        inFlight.completion = completion;
        inFlight.commandContext = std::move(context);
        inFlight.acquireCommandContext = std::move(acquireContext);
        inFlight.stagingBuffers = std::move(stagingBuffers);
        inFlight.retainedBytes = inFlight.request->GetDerivedPayloadBytes();
        m_stats.inFlightBytes += inFlight.retainedBytes;
        ++m_stats.accepted;
        if (m_workBudget)
        {
            if (admission.estimatedDeviceBytes)
                ++m_stats.estimatedDeviceUploads;
            else
                ++m_stats.queriedDeviceUploads;
        }
        m_inFlight.push_back(std::move(inFlight));
        return RenderUploadProcessCode::Accepted;
    }
    catch (...)
    {
        return FailBeforeSubmission(request, RenderResourceFailureCode::ResourceCreationFailed,
                                    RenderUploadProcessCode::ResourceCreationFailed);
    }

    bool RenderUploadProcessor::TryRetire(RenderResourceHandle handle, bool releaseAll)
    {
        if (releaseAll ? m_registry->Release(handle) : m_registry->RetirePending(handle))
            return true;
        // Registry retirement is transactional. Keep its ownership and the
        // exact failed handle until the host tears down the unhealthy owner.
        m_failedRetirement = handle;
        return false;
    }

    void RenderUploadProcessor::ProcessRelease(RenderResourceHandle handle)
    {
        if (HasRetirementFailure() || m_statusTable == nullptr || m_registry == nullptr ||
            m_submissionTracker == nullptr || !handle.IsValid())
        {
            return;
        }
        const RenderResourceStatus status = m_statusTable->Query(handle);
        if (status.code != RenderResourceStatusCode::Current ||
            status.state != RenderResourcePublicState::Evicting)
        {
            return;
        }

        for (InFlightUpload& upload : m_inFlight)
        {
            if (upload.handle == handle)
            {
                upload.cancelled = true;
                return;
            }
        }

        if (!m_registry->HasExactEntry(handle))
        {
            static_cast<void>(PublishTerminal(
                handle,
                RenderResourcePublicState::Released,
                RenderResourceFailureCode::Cancelled));
            return;
        }

        const GPUCompletionToken completion = m_registry->GetLastUse(handle);
        GPUCompletionStatus completionStatus =
            m_submissionTracker->Query(completion);
        if (completionStatus == GPUCompletionStatus::Pending &&
            m_submissionTracker->GetTopology().completionMode ==
                RHIQueueCompletionMode::CompatibilityWaitIdle)
        {
            completionStatus = m_submissionTracker->Wait(completion);
            ++m_stats.compatibilityWaits;
        }
        if (completionStatus == GPUCompletionStatus::Pending)
        {
            m_pendingReleases.push_back(PendingRelease{handle, completion});
            return;
        }

        if (TryRetire(handle, true))
        {
            static_cast<void>(PublishTerminal(
                handle,
                RenderResourcePublicState::Released,
                RenderResourceFailureCode::Cancelled));
        }
    }

    GPUCompletionStatus RenderUploadProcessor::PollCompletion()
    {
        if (HasRetirementFailure() || m_submissionTracker == nullptr)
        {
            return GPUCompletionStatus::Lost;
        }

        GPUCompletionStatus aggregate = GPUCompletionStatus::Completed;
        size_t index = 0;
        while (index < m_inFlight.size())
        {
            GPUCompletionStatus status =
                m_submissionTracker->Query(m_inFlight[index].completion);
            if (status == GPUCompletionStatus::Pending &&
                m_submissionTracker->GetTopology().completionMode ==
                    RHIQueueCompletionMode::CompatibilityWaitIdle)
            {
                status = m_submissionTracker->Wait(
                    m_inFlight[index].completion);
                ++m_stats.compatibilityWaits;
            }
            if (status == GPUCompletionStatus::Pending)
            {
                aggregate = GPUCompletionStatus::Pending;
                ++index;
                continue;
            }
            if (status == GPUCompletionStatus::Lost)
            {
                aggregate = GPUCompletionStatus::Lost;
            }
            else if (status == GPUCompletionStatus::CompatibilityWaitIdle &&
                     aggregate == GPUCompletionStatus::Completed)
            {
                aggregate = status;
            }
            CompleteInFlight(index, status);
            if (HasRetirementFailure())
                return GPUCompletionStatus::Lost;
        }

        index = 0;
        while (index < m_pendingReleases.size())
        {
            GPUCompletionStatus status = m_submissionTracker->Query(
                m_pendingReleases[index].completion);
            if (status == GPUCompletionStatus::Pending)
            {
                aggregate = GPUCompletionStatus::Pending;
                ++index;
                continue;
            }
            CompleteRelease(index, status);
            if (HasRetirementFailure())
                return GPUCompletionStatus::Lost;
        }
        return aggregate;
    }

    uint32 RenderUploadProcessor::GetInFlightCount() const
    {
        return static_cast<uint32>(m_inFlight.size());
    }

    bool RenderUploadProcessor::HasPendingCompletionWork() const noexcept
    {
        return !m_inFlight.empty() || !m_pendingReleases.empty();
    }

    bool RenderUploadProcessor::ValidateDependencies(
        const ResourceUploadRequest& request) const
    {
        for (RenderResourceHandle dependency : request.GetDependencies())
        {
            if (!m_registry->IsGPUReadyExact(dependency))
            {
                return false;
            }
        }

        const auto* material =
            std::get_if<MaterialUploadPayload>(&request.GetPayload());
        if (material == nullptr)
        {
            return true;
        }
        for (const MaterialUploadTextureBinding& binding :
             material->textureBindings)
        {
            const bool declared = std::find(request.GetDependencies().begin(),
                                            request.GetDependencies().end(),
                                            binding.texture) !=
                                  request.GetDependencies().end();
            if (!declared || m_registry->ResolveTexture(binding.texture) == nullptr)
            {
                return false;
            }
        }
        return true;
    }

    namespace
    {
        bool AddBytes(uint64& total, uint64 bytes) noexcept
        {
            if (bytes > (std::numeric_limits<uint64>::max)() - total)
                return false;
            total += bytes;
            return true;
        }

        struct BufferSpec
        {
            RenderMeshBufferSemantic semantic;
            RHIBufferUsage usage;
            UploadByteRange range;
        };

        std::array<BufferSpec, 10> MeshBufferSpecs(const MeshUploadPayload& payload)
        {
            const auto structured = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
            const auto& vg = payload.virtualGeometry;
            return {{
                {RenderMeshBufferSemantic::Position, RHIBufferUsage::Vertex, payload.positionRange},
                {RenderMeshBufferSemantic::Normal, RHIBufferUsage::Vertex, payload.normalRange},
                {RenderMeshBufferSemantic::UV, RHIBufferUsage::Vertex, payload.uvRange},
                {RenderMeshBufferSemantic::UV1, RHIBufferUsage::Vertex, payload.uv1Range},
                {RenderMeshBufferSemantic::Tangent, RHIBufferUsage::Vertex, payload.tangentRange},
                {RenderMeshBufferSemantic::BoneIndices, RHIBufferUsage::Vertex, payload.boneIndexRange},
                {RenderMeshBufferSemantic::BoneWeights, RHIBufferUsage::Vertex, payload.boneWeightRange},
                {RenderMeshBufferSemantic::Index, RHIBufferUsage::Index, payload.indexRange},
                {RenderMeshBufferSemantic::VirtualGeometryLeaves, structured,
                 vg ? vg->leaves : UploadByteRange{}},
                {RenderMeshBufferSemantic::VirtualGeometryTriangles, structured,
                 vg ? vg->triangles : UploadByteRange{}},
            }};
        }

        RHIBufferDesc MeshBufferDesc(const IRHIDevice& device, RHIBufferUsage usage,
                                     UploadByteRange range)
        {
            RHIBufferDesc bufferDesc;
            bufferDesc.size = range.size;
            bufferDesc.usage = usage | RHIBufferUsage::CopyDst;
            // Only the original vertex/index streams participate in BLAS construction.
            if (device.GetCapabilities().supportsRaytracing &&
                (usage == RHIBufferUsage::Vertex || usage == RHIBufferUsage::Index))
            {
                bufferDesc.usage =
                    bufferDesc.usage |
                    RHIBufferUsage::AccelerationStructureInput |
                    RHIBufferUsage::DeviceAddress |
                    RHIBufferUsage::ShaderResource;
            }
            bufferDesc.memoryType = RHIMemoryType::Default;
            bufferDesc.stride = range.stride;
            return bufferDesc;
        }

        RHIBufferDesc MaterialBufferDesc(uint64 size)
        {
            const uint64 constantBytes = AlignUp(size, 256);
            RHIBufferDesc bufferDesc;
            bufferDesc.size = constantBytes;
            bufferDesc.usage = RHIBufferUsage::Constant | RHIBufferUsage::CopyDst;
            bufferDesc.memoryType = RHIMemoryType::Default;
            return bufferDesc;
        }
    }

    bool RenderUploadProcessor::BuildMesh(
        RenderResourceHandle handle,
        const MeshUploadPayload& payload,
        RHICommandContext& context,
        std::vector<RHIStagingBufferRef>& stagingBuffers,
        UploadOwnershipTransfers& ownershipTransfers)
    {
        if (payload.positionRange.size == 0)
        {
            return false;
        }
        const std::span<const uint8> bytes = GetUploadPayloadBytes(payload);
        if (bytes.empty())
        {
            return false;
        }
        if (!m_registry->SetPendingMeshMetadata(handle, payload))
        {
            return false;
        }
        for (const BufferSpec& spec : MeshBufferSpecs(payload))
        {
            if (!RecordMeshBuffer(handle,
                                  spec.semantic,
                                  spec.usage,
                                  bytes,
                                  spec.range,
                                  context,
                                  stagingBuffers,
                                  ownershipTransfers))
            {
                return false;
            }
        }
        return true;
    }

    // One description drives admission and recording. Planning computes byte
    // counts without retaining a second vector of copy commands.
    static bool TextureLayout(const TextureUploadPayload& payload, RHIFormat format,
                              const IRHIDevice& device, RHITextureDesc& desc, uint64& uploadSize,
                              uint64& logicalBytes, std::vector<PreparedTextureSlice>* layouts)
    {
        const auto bytes = GetUploadPayloadBytes(payload);
        if (format == RHIFormat::Unknown || bytes.empty() ||
            payload.subresources.empty())
        {
            return false;
        }

        const bool compressed = IsCompressedFormat(format);
        const bool expandRGB8 =
            payload.createInfo.format == TextureUploadFormat::RGB8;
        const uint32 blockWidth = compressed ? 4U : 1U;
        const uint32 blockHeight = compressed ? 4U : 1U;
        const uint32 sourceBytesPerBlock =
            expandRGB8 ? 3U : GetFormatBytesPerPixel(format);
        if (sourceBytesPerBlock == 0)
        {
            return false;
        }

        uploadSize = 0;
        logicalBytes = 0;
        for (const TextureUploadSubresource& subresource :
             payload.subresources)
        {
            if (subresource.mipLevel >= payload.createInfo.mipLevels ||
                subresource.arrayLayer >= payload.createInfo.arrayLayers ||
                subresource.bytes.offset > bytes.size() ||
                subresource.bytes.size >
                    bytes.size() - subresource.bytes.offset)
            {
                return false;
            }

            const uint32 width = subresource.mipLevel >= 32U
                                     ? 1U
                                     : std::max(
                                           1U,
                                           payload.createInfo.width >>
                                               subresource.mipLevel);
            const uint32 height = subresource.mipLevel >= 32U
                                      ? 1U
                                      : std::max(
                                            1U,
                                            payload.createInfo.height >>
                                                subresource.mipLevel);
            const uint32 depth = subresource.mipLevel >= 32U
                                     ? 1U
                                     : std::max(
                                           1U,
                                           payload.createInfo.depth >>
                                               subresource.mipLevel);
            const uint64 rowBlocks =
                (static_cast<uint64>(width) + blockWidth - 1U) /
                blockWidth;
            const uint64 rowCount =
                (static_cast<uint64>(height) + blockHeight - 1U) /
                blockHeight;
            const uint64 sourceTightRowPitch =
                rowBlocks * sourceBytesPerBlock;
            const uint64 destinationTightRowPitch =
                expandRGB8 ? static_cast<uint64>(width) * 4U
                           : sourceTightRowPitch;
            if (rowCount > std::numeric_limits<uint32>::max() ||
                subresource.rowPitch < sourceTightRowPitch ||
                subresource.rowPitch >
                    std::numeric_limits<uint64>::max() / rowCount ||
                subresource.slicePitch <
                    subresource.rowPitch * rowCount ||
                subresource.slicePitch >
                    std::numeric_limits<uint64>::max() / depth ||
                subresource.bytes.size < subresource.slicePitch * depth)
            {
                return false;
            }

            const bool requiresTightRows =
                compressed &&
                device.GetBackendType() == RHIBackendType::OpenGL;
            if (!requiresTightRows &&
                destinationTightRowPitch >
                    std::numeric_limits<uint64>::max() - 255U)
            {
                return false;
            }
            const uint64 uploadRowPitch =
                requiresTightRows ? destinationTightRowPitch
                                  : AlignUp(destinationTightRowPitch, 256U);
            if (uploadRowPitch > std::numeric_limits<uint32>::max() ||
                uploadRowPitch >
                    std::numeric_limits<uint64>::max() / rowCount)
            {
                return false;
            }
            const uint64 uploadSlicePitch = uploadRowPitch * rowCount;

            for (uint32 depthSlice = 0; depthSlice < depth; ++depthSlice)
            {
                if (uploadSize >
                    std::numeric_limits<uint64>::max() - 511U)
                {
                    return false;
                }
                const uint64 uploadOffset = AlignUp(uploadSize, 512U);
                if (uploadSlicePitch >
                    std::numeric_limits<uint64>::max() - uploadOffset)
                {
                    return false;
                }
                if (!AddBytes(logicalBytes, destinationTightRowPitch * rowCount))
                    return false;
                if (layouts)
                {
                    layouts->push_back(PreparedTextureSlice{
                        EncodeTextureSubresource(
                            subresource.mipLevel,
                            subresource.arrayLayer,
                            payload.createInfo.mipLevels),
                        width,
                        height,
                        depthSlice,
                        static_cast<uint32>(rowCount),
                        subresource.bytes.offset +
                            subresource.slicePitch * depthSlice,
                        subresource.rowPitch,
                        sourceTightRowPitch,
                        uploadOffset,
                        uploadRowPitch,
                        expandRGB8,
                    });
                }
                uploadSize = uploadOffset + uploadSlicePitch;
            }
        }
        if (uploadSize == 0 ||
            uploadSize > std::numeric_limits<size_t>::max())
        {
            return false;
        }

        desc.width = payload.createInfo.width;
        desc.height = payload.createInfo.height;
        desc.depth = payload.createInfo.depth;
        desc.mipLevels = payload.createInfo.mipLevels;
        desc.arraySize = payload.createInfo.isCubemap
                             ? payload.createInfo.arrayLayers / 6U
                             : payload.createInfo.arrayLayers;
        desc.format = format;
        desc.usage = RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst;
        desc.dimension = payload.createInfo.isCubemap
                             ? RHITextureDimension::TextureCube
                             : (payload.createInfo.depth > 1
                                    ? RHITextureDimension::Texture3D
                                    : RHITextureDimension::Texture2D);
        return true;
    }

    bool RenderUploadProcessor::MeasureUpload(const ResourceUploadRequest& request,
                                              RenderUploadAdmission& admission) const
    {
        // The RHI reports descriptor allocation requirements, not allocator
        // overhead. A backend without a query still charges at least the full
        // destination payload, including all physical layers and expanded RGB.
        const auto addDevice = [&](IRHIDevice::MemoryRequirements memory, uint64 logicalBytes)
        {
            if (!logicalBytes || memory.size == (std::numeric_limits<uint64>::max)())
                return false;
            admission.estimatedDeviceBytes |= memory.size < logicalBytes;
            return AddBytes(admission.deviceBytes, (std::max)(logicalBytes, memory.size));
        };
        if (const auto* mesh = std::get_if<MeshUploadPayload>(&request.GetPayload()))
        {
            for (const auto& spec : MeshBufferSpecs(*mesh))
            {
                if (!spec.range.size)
                    continue;
                const auto desc = MeshBufferDesc(*m_device, spec.usage, spec.range);
                if (!AddBytes(admission.stagingBytes, desc.size) ||
                    !addDevice(m_device->GetBufferMemoryRequirements(desc), desc.size))
                    return false;
            }
        }
        else if (const auto* texture = std::get_if<TextureUploadPayload>(&request.GetPayload()))
        {
            RHITextureDesc desc;
            uint64 logicalBytes = 0;
            if (!TextureLayout(*texture, ToRHIFormat(texture->createInfo), *m_device,
                               desc, admission.stagingBytes, logicalBytes, nullptr) ||
                !addDevice(m_device->GetTextureMemoryRequirements(desc), logicalBytes))
                return false;
        }
        else if (const auto* material = std::get_if<MaterialUploadPayload>(&request.GetPayload()))
        {
            admission.stagingBytes = GetMaterialGPUConstantBytes(material->sourceData.transport.flags);
            const auto desc = MaterialBufferDesc(admission.stagingBytes);
            if (!addDevice(m_device->GetBufferMemoryRequirements(desc), desc.size))
                return false;
        }
        return admission.deviceBytes && admission.stagingBytes &&
               admission.deviceBytes <= (std::numeric_limits<uint64>::max)() - admission.stagingBytes;
    }

    bool RenderUploadProcessor::BuildTexture(
        RenderResourceHandle handle,
        const TextureUploadPayload& payload,
        RHICommandContext& context,
        std::vector<RHIStagingBufferRef>& stagingBuffers,
        UploadOwnershipTransfers& ownershipTransfers)
    {
        const std::span<const uint8> bytes = GetUploadPayloadBytes(payload);
        const RHIFormat format = ToRHIFormat(payload.createInfo);
        RHITextureDesc desc;
        std::vector<PreparedTextureSlice> layouts;
        uint64 uploadSize = 0;
        uint64 logicalBytes = 0;
        if (!TextureLayout(payload, format, *m_device, desc, uploadSize, logicalBytes, &layouts))
            return false;
        RHITextureRef texture = m_device->CreateTexture(desc);
        if (!texture ||
            !m_registry->SetPendingTexture(handle,
                                           texture,
                                           bytes.size(),
                                           MakeRHITextureAccessSnapshot(
                                               RHIResourceState::Common,
                                               RHIShaderStage::All,
                                               GPUQueueDomain::Graphics,
                                               RHIContentValidity::Valid)))
        {
            return false;
        }

        RHIStagingBufferDesc stagingDesc;
        stagingDesc.size = uploadSize;
        RHIStagingBufferRef staging =
            m_device->CreateStagingBuffer(stagingDesc);
        if (!staging || (m_workBudget && staging->GetSize() < uploadSize))
        {
            return false;
        }
        void* mapped = staging->Map(0, uploadSize);
        if (mapped == nullptr)
        {
            return false;
        }
        auto* destination = static_cast<uint8*>(mapped);
        std::memset(destination, 0, static_cast<size_t>(uploadSize));
        for (const PreparedTextureSlice& layout : layouts)
        {
            const uint8* source =
                bytes.data() + layout.sourceOffset;
            for (uint32 row = 0; row < layout.rowCount; ++row)
            {
                const uint8* sourceRow =
                    source + row * layout.sourceRowPitch;
                uint8* destinationRow =
                    destination + layout.uploadOffset +
                    row * layout.uploadRowPitch;
                if (!layout.expandRGB8)
                {
                    std::memcpy(destinationRow,
                                sourceRow,
                                static_cast<size_t>(
                                    layout.sourceTightRowPitch));
                    continue;
                }
                for (uint32 pixel = 0; pixel < layout.width; ++pixel)
                {
                    destinationRow[pixel * 4U + 0U] =
                        sourceRow[pixel * 3U + 0U];
                    destinationRow[pixel * 4U + 1U] =
                        sourceRow[pixel * 3U + 1U];
                    destinationRow[pixel * 4U + 2U] =
                        sourceRow[pixel * 3U + 2U];
                    destinationRow[pixel * 4U + 3U] = 255U;
                }
            }
        }
        if (!staging->CommitMappedWrite())
        {
            return false;
        }

        context.TextureBarrier(texture.Get(),
                               RHIResourceState::Undefined,
                               RHIResourceState::CopyDest);
        for (const PreparedTextureSlice& layout : layouts)
        {
            RHIBufferTextureCopyDesc copy;
            copy.bufferOffset = layout.uploadOffset;
            copy.bufferRowPitch =
                static_cast<uint32>(layout.uploadRowPitch);
            copy.bufferImageHeight = layout.rowCount;
            copy.textureSubresource = layout.subresource;
            copy.textureRegion = {0, 0, layout.width, layout.height};
            copy.textureDepthSlice = layout.depthSlice;
            context.CopyBufferToTexture(staging->GetBuffer(), texture.Get(), copy);
        }
        const RHITextureBarrier finalBarrier =
            MakeUploadFinalBarrier(m_device, texture.Get());
        context.TextureBarrier(finalBarrier);
        if (RequiresUploadOwnershipAcquire(m_device))
        {
            ownershipTransfers.textureBarriers.push_back(finalBarrier);
        }
        stagingBuffers.push_back(std::move(staging));
        return true;
    }

    bool RenderUploadProcessor::BuildMaterial(
        RenderResourceHandle handle,
        const MaterialUploadPayload& payload,
        RHICommandContext& context,
        std::vector<RHIStagingBufferRef>& stagingBuffers,
        UploadOwnershipTransfers& ownershipTransfers)
    {
        if (!m_registry->SetPendingMaterialMetadata(handle, payload) ||
            !RecordMaterialConstants(handle,
                                     payload,
                                     context,
                                     stagingBuffers,
                                     ownershipTransfers))
        {
            return false;
        }
        for (const MaterialUploadTextureBinding& binding :
             payload.textureBindings)
        {
            RHISamplerRef sampler = m_device->CreateSampler(ToSamplerDesc(binding));
            if (!sampler ||
                !m_registry->AddPendingMaterialSampler(handle,
                                                       std::move(sampler)))
            {
                return false;
            }
        }
        return true;
    }

    bool RenderUploadProcessor::RecordMeshBuffer(
        RenderResourceHandle handle,
        RenderMeshBufferSemantic semantic,
        RHIBufferUsage usage,
        std::span<const uint8> bytes,
        UploadByteRange range,
        RHICommandContext& context,
        std::vector<RHIStagingBufferRef>& stagingBuffers,
        UploadOwnershipTransfers& ownershipTransfers)
    {
        if (range.size == 0)
        {
            return true;
        }
        if (range.offset > bytes.size() ||
            range.size > bytes.size() - range.offset)
        {
            return false;
        }

        const auto bufferDesc = MeshBufferDesc(*m_device, usage, range);
        RHIBufferRef buffer = m_device->CreateBuffer(bufferDesc);
        if (!buffer ||
            !m_registry->AddPendingMeshBuffer(handle,
                                              semantic,
                                              buffer,
                                              range.size,
                                              MakeRHIBufferAccessSnapshot(
                                                  RHIResourceState::Common,
                                                  RHIShaderStage::All,
                                                  GPUQueueDomain::Graphics,
                                                  RHIContentValidity::Valid)))
        {
            return false;
        }

        RHIStagingBufferDesc stagingDesc;
        stagingDesc.size = range.size;
        RHIStagingBufferRef staging =
            m_device->CreateStagingBuffer(stagingDesc);
        if (!staging || (m_workBudget && staging->GetSize() < range.size))
        {
            return false;
        }
        void* mapped = staging->Map(0, range.size);
        if (mapped == nullptr)
        {
            return false;
        }
        std::memcpy(mapped,
                    bytes.data() + static_cast<size_t>(range.offset),
                    static_cast<size_t>(range.size));
        if (!staging->CommitMappedWrite())
        {
            return false;
        }
        context.CopyBuffer(staging->GetBuffer(),
                           buffer.Get(),
                           0,
                           0,
                           range.size);
        const RHIBufferBarrier finalBarrier =
            MakeUploadFinalBarrier(m_device, buffer.Get());
        context.BufferBarrier(finalBarrier);
        if (RequiresUploadOwnershipAcquire(m_device))
        {
            ownershipTransfers.bufferBarriers.push_back(finalBarrier);
        }
        stagingBuffers.push_back(std::move(staging));
        return true;
    }

    bool RenderUploadProcessor::RecordMaterialConstants(
        RenderResourceHandle handle,
        const MaterialUploadPayload& payload,
        RHICommandContext& context,
        std::vector<RHIStagingBufferRef>& stagingBuffers,
        UploadOwnershipTransfers& ownershipTransfers)
    {
        static_assert(std::is_trivially_copyable_v<MaterialGPUConstantsV3>);
        const uint64 byteCount = GetMaterialGPUConstantBytes(payload.sourceData.transport.flags);
        MaterialGPUConstantsV3 constants;
        constants.base = EncodeMaterialGPUConstants(
            payload.staticDescriptor, payload.sourceData, payload.textureBindings, handle.slot);
        if (payload.sourceData.transport.flags)
            constants.transport = EncodeMaterialTransportParameters(payload.sourceData);
        const auto bufferDesc = MaterialBufferDesc(byteCount);
        const uint64 constantBytes = bufferDesc.size;
        RHIBufferRef buffer = m_device->CreateBuffer(bufferDesc);
        if (!buffer ||
            !m_registry->SetPendingMaterialConstants(handle,
                                                     buffer,
                                                     constantBytes,
                                                     MakeRHIBufferAccessSnapshot(
                                                         RHIResourceState::Common,
                                                         RHIShaderStage::All,
                                                         GPUQueueDomain::Graphics,
                                                         RHIContentValidity::Valid)))
        {
            return false;
        }

        RHIStagingBufferDesc stagingDesc;
        stagingDesc.size = byteCount;
        RHIStagingBufferRef staging =
            m_device->CreateStagingBuffer(stagingDesc);
        if (!staging || (m_workBudget && staging->GetSize() < byteCount))
        {
            return false;
        }
        void* mapped = staging->Map(0, byteCount);
        if (mapped == nullptr)
        {
            return false;
        }
        std::memcpy(mapped, &constants, byteCount);
        if (!staging->CommitMappedWrite())
        {
            return false;
        }
        context.CopyBuffer(staging->GetBuffer(),
                           buffer.Get(),
                           0,
                           0,
                           byteCount);
        const RHIBufferBarrier finalBarrier =
            MakeUploadFinalBarrier(m_device, buffer.Get());
        context.BufferBarrier(finalBarrier);
        if (RequiresUploadOwnershipAcquire(m_device))
        {
            ownershipTransfers.bufferBarriers.push_back(finalBarrier);
        }
        stagingBuffers.push_back(std::move(staging));
        return true;
    }

    RenderUploadProcessCode RenderUploadProcessor::FailBeforeSubmission(
        ResourceUploadRequestRef& request,
        RenderResourceFailureCode failure,
        RenderUploadProcessCode code)
    {
        const RenderResourceHandle handle =
            request == nullptr ? RenderResourceHandle{} : request->GetHandle();
        const bool replacement = request != nullptr &&
                                 request->GetOperation() ==
                                     RenderResourceContentOperation::Replace;
        ++m_stats.failed;
        const RenderResourceStatus status = m_statusTable->Query(handle);
        const bool cancelled = status.code == RenderResourceStatusCode::Current &&
                               status.state == RenderResourcePublicState::Evicting;
        if ((cancelled || m_registry->HasPending(handle)) && !TryRetire(handle, cancelled))
        {
            m_failedRequest = std::move(request);
            return RenderUploadProcessCode::RetirementFailed;
        }
        request.reset();
        if (cancelled)
        {
            ++m_stats.cancelled;
            static_cast<void>(PublishTerminal(
                handle,
                RenderResourcePublicState::Released,
                RenderResourceFailureCode::Cancelled));
        }
        else
        {
            static_cast<void>(PublishTerminal(
                handle,
                replacement ? RenderResourcePublicState::GPUReady
                            : RenderResourcePublicState::Failed,
                failure));
        }
        return code;
    }

    void RenderUploadProcessor::CompleteInFlight(
        size_t index,
        GPUCompletionStatus completionStatus)
    {
        InFlightUpload& upload = m_inFlight[index];
        const RenderResourceHandle handle = upload.handle;
        const bool replacement =
            upload.request != nullptr &&
            upload.request->GetOperation() ==
                RenderResourceContentOperation::Replace;
        const RenderResourceStatus status = m_statusTable->Query(handle);
        const bool cancelled = upload.cancelled ||
                               (status.code == RenderResourceStatusCode::Current &&
                                status.state == RenderResourcePublicState::Evicting);

        RenderResourcePublicState terminalState =
            RenderResourcePublicState::Failed;
        RenderResourceFailureCode failure =
            RenderResourceFailureCode::RuntimeFailure;
        bool publishCommittedContentRevision = false;
        if (cancelled)
        {
            if (!TryRetire(handle, true))
                return;
            terminalState = RenderResourcePublicState::Released;
            failure = RenderResourceFailureCode::Cancelled;
            ++m_stats.cancelled;
        }
        else if (completionStatus == GPUCompletionStatus::Lost)
        {
            if (!TryRetire(handle, false))
                return;
            failure = RenderResourceFailureCode::DeviceLost;
            ++m_stats.failed;
        }
        else if (IsCompletionSatisfied(completionStatus) &&
                 m_registry->Commit(handle))
        {
            terminalState = RenderResourcePublicState::GPUReady;
            failure = RenderResourceFailureCode::None;
            publishCommittedContentRevision = true;
            ++m_stats.completed;
        }
        else
        {
            if (!TryRetire(handle, false))
                return;
            if (replacement && completionStatus != GPUCompletionStatus::Lost)
            {
                terminalState = RenderResourcePublicState::GPUReady;
            }
            ++m_stats.failed;
        }

        m_stats.inFlightBytes -= upload.retainedBytes;
        upload.request.reset();
        // Swap-removal assigns members in declaration order. Drop the staging
        // references before move-assigning the lease of the last live request.
        upload.stagingBuffers.clear();
        if (index + 1U != m_inFlight.size())
        {
            m_inFlight[index] = std::move(m_inFlight.back());
        }
        m_inFlight.pop_back();
        static_cast<void>(PublishTerminal(handle,
                                          terminalState,
                                          failure,
                                          publishCommittedContentRevision));
    }

    void RenderUploadProcessor::CompleteRelease(
        size_t index,
        GPUCompletionStatus)
    {
        const RenderResourceHandle handle = m_pendingReleases[index].handle;
        if (!TryRetire(handle, true))
            return;
        if (index + 1U != m_pendingReleases.size())
        {
            m_pendingReleases[index] = m_pendingReleases.back();
        }
        m_pendingReleases.pop_back();
        static_cast<void>(PublishTerminal(
            handle,
            RenderResourcePublicState::Released,
            RenderResourceFailureCode::Cancelled));
    }

    bool RenderUploadProcessor::PublishTerminal(
        RenderResourceHandle handle,
        RenderResourcePublicState state,
        RenderResourceFailureCode failure,
        bool publishCommittedContentRevision)
    {
        const RenderResourceStatus observed = m_statusTable->Query(handle);
        if (observed.code != RenderResourceStatusCode::Current)
        {
            return false;
        }
        uint64 contentRevision = observed.committedContentRevision;
        if (publishCommittedContentRevision)
        {
            contentRevision = m_registry->GetContentRevision(handle);
            if (contentRevision == 0)
            {
                return false;
            }
        }
        if ((state == RenderResourcePublicState::Released &&
             observed.state != RenderResourcePublicState::Evicting) ||
            ((state == RenderResourcePublicState::GPUReady ||
              state == RenderResourcePublicState::Failed) &&
             observed.state != RenderResourcePublicState::Uploading &&
             observed.state != RenderResourcePublicState::Replacing))
        {
            return false;
        }
        return m_statusTable->CompareExchange(
            handle,
            PackedRenderResourceStatus{handle.generation,
                                       observed.state,
                                       observed.failure},
            PackedRenderResourceStatus{handle.generation,
                                       state,
                                       failure,
                                       contentRevision},
            RenderStatusWriter::Render);
    }

    RHIFormat RenderUploadProcessor::ToRHIFormat(
        const TextureUploadCreateInfo& info)
    {
        switch (info.format)
        {
            case TextureUploadFormat::RGBA8:
                return info.isSRGB ? RHIFormat::RGBA8_UNORM_SRGB
                                   : RHIFormat::RGBA8_UNORM;
            case TextureUploadFormat::RGBA16F:
                return RHIFormat::RGBA16_FLOAT;
            case TextureUploadFormat::RGBA32F:
                return RHIFormat::RGBA32_FLOAT;
            case TextureUploadFormat::RGB8:
                return info.isSRGB ? RHIFormat::RGBA8_UNORM_SRGB
                                   : RHIFormat::RGBA8_UNORM;
            case TextureUploadFormat::RG8:
                return RHIFormat::RG8_UNORM;
            case TextureUploadFormat::R8:
                return RHIFormat::R8_UNORM;
            case TextureUploadFormat::BC1:
                return info.isSRGB ? RHIFormat::BC1_UNORM_SRGB
                                   : RHIFormat::BC1_UNORM;
            case TextureUploadFormat::BC3:
                return info.isSRGB ? RHIFormat::BC3_UNORM_SRGB
                                   : RHIFormat::BC3_UNORM;
            case TextureUploadFormat::BC5:
                return RHIFormat::BC5_UNORM;
            case TextureUploadFormat::BC7:
                return info.isSRGB ? RHIFormat::BC7_UNORM_SRGB
                                   : RHIFormat::BC7_UNORM;
            case TextureUploadFormat::Unknown:
            default:
                return RHIFormat::Unknown;
        }
    }

    RHISamplerDesc RenderUploadProcessor::ToSamplerDesc(
        const MaterialUploadTextureBinding& binding)
    {
        auto address = [](MaterialUploadWrapMode value)
        {
            switch (value)
            {
                case MaterialUploadWrapMode::MirrorRepeat:
                    return RHIAddressMode::MirrorRepeat;
                case MaterialUploadWrapMode::ClampToEdge:
                    return RHIAddressMode::ClampToEdge;
                case MaterialUploadWrapMode::ClampToBorder:
                    return RHIAddressMode::ClampToBorder;
                case MaterialUploadWrapMode::Repeat:
                default:
                    return RHIAddressMode::Repeat;
            }
        };

        RHISamplerDesc desc;
        desc.magFilter =
            binding.magFilter == MaterialUploadFilterMode::Nearest
                ? RHIFilterMode::Nearest
                : RHIFilterMode::Linear;
        switch (binding.minFilter)
        {
            case MaterialUploadFilterMode::Nearest:
                desc.minFilter = RHIFilterMode::Nearest;
                desc.mipFilter = RHIFilterMode::Nearest;
                desc.maxLod = 0.0f;
                break;
            case MaterialUploadFilterMode::Linear:
                desc.minFilter = RHIFilterMode::Linear;
                desc.mipFilter = RHIFilterMode::Nearest;
                desc.maxLod = 0.0f;
                break;
            case MaterialUploadFilterMode::NearestMipmapNearest:
                desc.minFilter = RHIFilterMode::Nearest;
                desc.mipFilter = RHIFilterMode::Nearest;
                break;
            case MaterialUploadFilterMode::LinearMipmapNearest:
                desc.minFilter = RHIFilterMode::Linear;
                desc.mipFilter = RHIFilterMode::Nearest;
                break;
            case MaterialUploadFilterMode::NearestMipmapLinear:
                desc.minFilter = RHIFilterMode::Nearest;
                desc.mipFilter = RHIFilterMode::Linear;
                break;
            case MaterialUploadFilterMode::LinearMipmapLinear:
            default:
                desc.minFilter = RHIFilterMode::Linear;
                desc.mipFilter = RHIFilterMode::Linear;
                break;
        }
        desc.addressU = address(binding.wrapS);
        desc.addressV = address(binding.wrapT);
        return desc;
    }
} // namespace RVX
