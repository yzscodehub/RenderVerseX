#include "Resources/RenderResourceRegistry.h"
#include "Resources/RenderRetirementQueue.h"
#include "Resources/RenderSubmissionTracker.h"
#include "Resources/RenderUploadProcessor.h"
#include "Render/Material/MaterialGPUData.h"
#include "RHI/RHICapabilities.h"
#include "RHI/RHICommandContext.h"
#include "RHI/RHIDevice.h"
#include "Runtime/RenderResourceGateway.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <vector>

namespace RVX
{
namespace
{
    struct DestructionState
    {
        bool destroyed = false;
    };

    class FakeBuffer : public RHIBuffer
    {
    public:
        FakeBuffer(const RHIBufferDesc& desc,
                   std::shared_ptr<DestructionState> destruction = {})
            : m_desc(desc),
              m_storage(static_cast<size_t>(desc.size)),
              m_destruction(std::move(destruction))
        {
        }

        ~FakeBuffer() override
        {
            if (m_destruction)
            {
                m_destruction->destroyed = true;
            }
        }

        uint64 GetSize() const override { return m_desc.size; }
        RHIBufferUsage GetUsage() const override { return m_desc.usage; }
        RHIMemoryType GetMemoryType() const override { return m_desc.memoryType; }
        uint32 GetStride() const override { return m_desc.stride; }
        void* Map() override
        {
            return m_storage.empty() ? nullptr : m_storage.data();
        }
        void Unmap() override {}

    private:
        RHIBufferDesc m_desc;
        std::vector<uint8> m_storage;
        std::shared_ptr<DestructionState> m_destruction;
    };

    class FailingCommitBuffer final : public FakeBuffer
    {
    public:
        FailingCommitBuffer(const RHIBufferDesc& desc,
                            std::shared_ptr<DestructionState> destruction = {})
            : FakeBuffer(desc, std::move(destruction))
        {
        }

        bool CommitMappedWrite() override
        {
            ++m_commitCount;
            return false;
        }

        uint32 m_commitCount = 0;
    };

    class FakeTexture final : public RHITexture
    {
    public:
        explicit FakeTexture(const RHITextureDesc& desc)
            : m_desc(desc)
        {
        }

        uint32 GetWidth() const override { return m_desc.width; }
        uint32 GetHeight() const override { return m_desc.height; }
        uint32 GetDepth() const override { return m_desc.depth; }
        uint32 GetMipLevels() const override { return m_desc.mipLevels; }
        uint32 GetArraySize() const override { return m_desc.arraySize; }
        RHIFormat GetFormat() const override { return m_desc.format; }
        RHITextureUsage GetUsage() const override { return m_desc.usage; }
        RHITextureDimension GetDimension() const override
        {
            return m_desc.dimension;
        }
        RHISampleCount GetSampleCount() const override
        {
            return m_desc.sampleCount;
        }

    private:
        RHITextureDesc m_desc;
    };

    class FakeSampler final : public RHISampler
    {
    };

    class FakeStagingBuffer final : public RHIStagingBuffer
    {
    public:
        explicit FakeStagingBuffer(const RHIStagingBufferDesc& desc,
                                   bool failCommit = false)
            : m_size(desc.size)
        {
            RHIBufferDesc bufferDesc;
            bufferDesc.size = desc.size;
            bufferDesc.usage = RHIBufferUsage::CopySrc;
            bufferDesc.memoryType = RHIMemoryType::Upload;
            m_buffer = RHIBufferRef(new FakeBuffer(bufferDesc));
            m_storage.resize(static_cast<size_t>(desc.size));
            m_failCommit = failCommit;
        }

        void* Map(uint64 offset = 0, uint64 size = RVX_WHOLE_SIZE) override
        {
            const uint64 mappedSize = size == RVX_WHOLE_SIZE
                                          ? m_size - offset
                                          : size;
            if (offset > m_size || mappedSize > m_size - offset)
            {
                return nullptr;
            }
            return m_storage.data() + static_cast<size_t>(offset);
        }
        void Unmap() override { ++m_unmapCount; }
        bool CommitMappedWrite() override
        {
            ++m_commitCount;
            if (m_failCommit)
            {
                return false;
            }
            Unmap();
            return true;
        }
        uint64 GetSize() const override { return m_size; }
        RHIBuffer* GetBuffer() const override { return m_buffer.Get(); }
        const std::vector<uint8>& GetStorage() const { return m_storage; }
        uint32 GetCommitCount() const { return m_commitCount; }
        uint32 GetUnmapCount() const { return m_unmapCount; }

    private:
        uint64 m_size = 0;
        RHIBufferRef m_buffer;
        std::vector<uint8> m_storage;
        bool m_failCommit = false;
        uint32 m_commitCount = 0;
        uint32 m_unmapCount = 0;
    };

    class FakeCommandContext final : public RHICommandContext
    {
    public:
        struct BufferCopy
        {
            RHIBuffer* source = nullptr;
            RHIBuffer* destination = nullptr;
            uint64 sourceOffset = 0;
            uint64 destinationOffset = 0;
            uint64 size = 0;
        };

        explicit FakeCommandContext(RHICommandQueueType queueType)
            : m_queueType(queueType)
        {
        }

        RHICommandQueueType GetQueueType() const override { return m_queueType; }
        void Begin() override { ++beginCount; }
        void End() override { ++endCount; }
        void Reset() override {}
        void BeginEvent(const char*, uint32 = 0) override {}
        void EndEvent() override {}
        void SetMarker(const char*, uint32 = 0) override {}
        void BufferBarrier(const RHIBufferBarrier&) override {}
        void TextureBarrier(const RHITextureBarrier&) override {}
        void Barriers(std::span<const RHIBufferBarrier>,
                      std::span<const RHITextureBarrier>) override {}
        void BeginBarrier(const RHIBufferBarrier&) override {}
        void BeginBarrier(const RHITextureBarrier&) override {}
        void EndBarrier(const RHIBufferBarrier&) override {}
        void EndBarrier(const RHITextureBarrier&) override {}
        void BeginRenderPass(const RHIRenderPassDesc&) override {}
        void EndRenderPass() override {}
        void SetPipeline(RHIPipeline*) override {}
        void SetVertexBuffer(uint32, RHIBuffer*, uint64 = 0) override {}
        void SetVertexBuffers(uint32,
                              std::span<RHIBuffer* const>,
                              std::span<const uint64> = {}) override {}
        void SetIndexBuffer(RHIBuffer*, RHIFormat, uint64 = 0) override {}
        void SetDescriptorSet(uint32,
                              RHIDescriptorSet*,
                              std::span<const uint32> = {}) override {}
        void SetPushConstants(const void*, uint32, uint32 = 0) override {}
        void SetViewport(const RHIViewport&) override {}
        void SetViewports(std::span<const RHIViewport>) override {}
        void SetScissor(const RHIRect&) override {}
        void SetScissors(std::span<const RHIRect>) override {}
        void Draw(uint32, uint32 = 1, uint32 = 0, uint32 = 0) override {}
        void DrawIndexed(uint32,
                         uint32 = 1,
                         uint32 = 0,
                         int32 = 0,
                         uint32 = 0) override {}
        void DrawIndirect(RHIBuffer*, uint64, uint32, uint32) override {}
        void DrawIndexedIndirect(RHIBuffer*, uint64, uint32, uint32) override {}
        void Dispatch(uint32, uint32, uint32) override {}
        void DispatchIndirect(RHIBuffer*, uint64) override {}
        void CopyBuffer(RHIBuffer* source,
                        RHIBuffer* destination,
                        uint64 sourceOffset,
                        uint64 destinationOffset,
                        uint64 size) override
        {
            ++copyBufferCount;
            bufferCopies.push_back(
                {source, destination, sourceOffset, destinationOffset, size});
        }
        void CopyTexture(RHITexture*,
                         RHITexture*,
                         const RHITextureCopyDesc& = {}) override {}
        void CopyBufferToTexture(
            RHIBuffer*,
            RHITexture*,
            const RHIBufferTextureCopyDesc& desc) override
        {
            ++copyTextureCount;
            textureCopies.push_back(desc);
        }
        void CopyTextureToBuffer(
            RHITexture*,
            RHIBuffer*,
            const RHIBufferTextureCopyDesc&) override {}
        void BeginQuery(RHIQueryPool*, uint32) override {}
        void EndQuery(RHIQueryPool*, uint32) override {}
        void WriteTimestamp(RHIQueryPool*, uint32) override {}
        void ResolveQueries(RHIQueryPool*,
                            uint32,
                            uint32,
                            RHIBuffer*,
                            uint64) override {}
        void ResetQueries(RHIQueryPool*, uint32, uint32) override {}
        void SetStencilReference(uint32) override {}
        void SetBlendConstants(const float[4]) override {}
        void SetDepthBias(float, float, float = 0.0f) override {}
        void SetDepthBounds(float, float) override {}
        void SetStencilReferenceSeparate(uint32, uint32) override {}
        void SetLineWidth(float) override {}
        void SignalFence(RHIFence*, uint64) override {}
        void WaitFence(RHIFence*, uint64) override {}

        uint32 beginCount = 0;
        uint32 endCount = 0;
        uint32 copyBufferCount = 0;
        uint32 copyTextureCount = 0;
        std::vector<BufferCopy> bufferCopies;
        std::vector<RHIBufferTextureCopyDesc> textureCopies;

    private:
        RHICommandQueueType m_queueType = RHICommandQueueType::Graphics;
    };

    class FakeFence final : public RHIFence
    {
    public:
        explicit FakeFence(uint64 initialValue)
            : m_completed(initialValue), m_next(initialValue + 1U)
        {
        }

        uint64 GetCompletedValue() const override { return m_completed; }
        void Signal(uint64 value) override { Complete(value); }
        void SignalOnQueue(uint64 value, RHICommandQueueType) override
        {
            Complete(value);
        }
        void Wait(uint64 value, uint64 = UINT64_MAX) override
        {
            Complete(value);
        }
        uint64 Allocate() { return m_next++; }
        void Complete(uint64 value)
        {
            m_completed = std::max(m_completed, value);
            m_next = std::max(m_next, value + 1U);
        }

    private:
        uint64 m_completed = 0;
        uint64 m_next = 1;
    };

    RHICapabilities MakeCapabilities(bool compatibility = false)
    {
        RHICapabilities capabilities;
        capabilities.backendType = RHIBackendType::DX12;
        capabilities.adapterName = "RenderResourceRuntimeValidation";
        capabilities.driverVersion = "1";
        capabilities.supportsComputePipeline = true;
        capabilities.supportsDescriptorSets = true;
        capabilities.supportsDynamicDescriptorOffsets = true;
        capabilities.maxDescriptorSets = 4;
        capabilities.supportsExplicitResourceBarriers = true;
        capabilities.supportsDefaultQueueFenceSignal = true;
        capabilities.supportsExplicitQueueFenceSignal = true;
        capabilities.supportsMultiQueueBatchSubmit = !compatibility;
        capabilities.supportsAsyncCompute = true;
        capabilities.dx12.resourceBindingTier = 2;
        if (compatibility)
        {
            capabilities.backendType = RHIBackendType::DX11;
            capabilities.supportsDefaultQueueFenceSignal = false;
            capabilities.supportsExplicitQueueFenceSignal = false;
            capabilities.emulatesQueueFences = true;
            capabilities.supportsAsyncCompute = false;
            capabilities.queueTopology.completionMode =
                RHIQueueCompletionMode::CompatibilityWaitIdle;
            capabilities.queueTopology.logicalQueueDomains = {
                GPUQueueDomain::Graphics,
                GPUQueueDomain::Graphics,
                GPUQueueDomain::Graphics};
            capabilities.queueTopology.activeDomainCount = 1;
            return capabilities;
        }
        capabilities.queueTopology.completionMode =
            RHIQueueCompletionMode::NativeTimeline;
        capabilities.queueTopology.logicalQueueDomains = {
            GPUQueueDomain::Graphics,
            GPUQueueDomain::Compute,
            GPUQueueDomain::Copy};
        capabilities.queueTopology.activeDomainCount = 3;
        return capabilities;
    }

    class FakeDevice final : public IRHIDevice
    {
    public:
        explicit FakeDevice(bool compatibility = false)
            : capabilities(MakeCapabilities(compatibility))
        {
        }

        RHIBufferRef CreateBuffer(const RHIBufferDesc& desc) override
        {
            if (ShouldFailCreate())
            {
                return {};
            }
            createdBufferDescs.push_back(desc);
            auto state = std::make_shared<DestructionState>();
            resourceBufferStates.push_back(state);
            if (failNextBufferMappedWriteCommit)
            {
                failNextBufferMappedWriteCommit = false;
                RHIBufferRef failing(new FailingCommitBuffer(
                    desc, std::move(state)));
                return failing;
            }
            return RHIBufferRef(new FakeBuffer(desc, std::move(state)));
        }
        RHITextureRef CreateTexture(const RHITextureDesc& desc) override
        {
            return ShouldFailCreate() ? RHITextureRef{}
                                      : RHITextureRef(new FakeTexture(desc));
        }
        RHITextureViewRef CreateTextureView(
            RHITexture*,
            const RHITextureViewDesc& = {}) override
        {
            return {};
        }
        RHISamplerRef CreateSampler(const RHISamplerDesc&) override
        {
            return ShouldFailCreate() ? RHISamplerRef{}
                                      : RHISamplerRef(new FakeSampler());
        }
        RHIShaderRef CreateShader(const RHIShaderDesc&) override { return {}; }
        RHIHeapRef CreateHeap(const RHIHeapDesc&) override { return {}; }
        RHITextureRef CreatePlacedTexture(
            RHIHeap*,
            uint64,
            const RHITextureDesc&) override
        {
            return {};
        }
        RHIBufferRef CreatePlacedBuffer(
            RHIHeap*,
            uint64,
            const RHIBufferDesc&) override
        {
            return {};
        }
        MemoryRequirements GetTextureMemoryRequirements(
            const RHITextureDesc&) override
        {
            ++memoryQueries;
            return {textureRequirement, 0};
        }
        MemoryRequirements GetBufferMemoryRequirements(
            const RHIBufferDesc&) override
        {
            ++memoryQueries;
            return {bufferRequirement, 0};
        }
        RHIDescriptorSetLayoutRef CreateDescriptorSetLayout(
            const RHIDescriptorSetLayoutDesc&) override
        {
            return {};
        }
        RHIPipelineLayoutRef CreatePipelineLayout(
            const RHIPipelineLayoutDesc&) override
        {
            return {};
        }
        RHIPipelineRef CreateGraphicsPipeline(
            const RHIGraphicsPipelineDesc&) override
        {
            return {};
        }
        RHIPipelineRef CreateComputePipeline(
            const RHIComputePipelineDesc&) override
        {
            return {};
        }
        RHIDescriptorSetRef CreateDescriptorSet(
            const RHIDescriptorSetDesc&) override
        {
            return {};
        }
        RHIQueryPoolRef CreateQueryPool(const RHIQueryPoolDesc&) override
        {
            return {};
        }
        RHICommandContextRef CreateCommandContext(
            RHICommandQueueType type) override
        {
            if (failContextCreation)
            {
                return {};
            }
            RHICommandContextRef context(new FakeCommandContext(type));
            commandContexts.push_back(context);
            return context;
        }
        uint64 SubmitCommandContext(RHICommandContext*,
                                    RHIFence* signalFence) override
        {
            ++submitCount;
            if (failSubmit || signalFence == nullptr)
            {
                return 0;
            }
            lastFence = static_cast<FakeFence*>(signalFence);
            lastSubmittedValue = lastFence->Allocate();
            return lastSubmittedValue;
        }
        uint64 SubmitCommandContexts(
            std::span<RHICommandContext* const>,
            RHIFence* signalFence) override
        {
            ++submitCount;
            if (failSubmit || signalFence == nullptr)
            {
                return 0;
            }
            lastFence = static_cast<FakeFence*>(signalFence);
            lastSubmittedValue = lastFence->Allocate();
            return lastSubmittedValue;
        }
        RHISwapChainRef CreateSwapChain(const RHISwapChainDesc&) override
        {
            return {};
        }
        RHIFenceRef CreateFence(uint64 initialValue = 0) override
        {
            RHIFenceRef fence(new FakeFence(initialValue));
            fences.push_back(fence);
            return fence;
        }
        void WaitForFence(RHIFence* fence, uint64 value) override
        {
            fence->Wait(value);
        }
        void WaitIdle() override
        {
            ++waitIdleCount;
            if (lastFence != nullptr)
            {
                lastFence->Complete(lastSubmittedValue);
            }
        }
        void BeginFrame() override {}
        void EndFrame() override {}
        uint32 GetCurrentFrameIndex() const override { return 0; }
        RHIStagingBufferRef CreateStagingBuffer(
            const RHIStagingBufferDesc& desc) override
        {
            if (failStagingCreation)
            {
                return {};
            }
            ++stagingCreateCount;
            const bool failCommit = failNextStagingCommit ||
                                    (failStagingCommitAtCreation != 0 &&
                                     stagingCreateCount ==
                                         failStagingCommitAtCreation);
            failNextStagingCommit = false;
            if (throwOnStaging)
                throw std::runtime_error("injected staging allocation failure");
            auto real = desc;
            real.size += stagingPadding;
            RHIStagingBufferRef staging(new FakeStagingBuffer(real, failCommit));
            if (inspectStaging) inspectedStaging.push_back(staging);
            lastStagingOwner = staging;
            lastStaging = static_cast<FakeStagingBuffer*>(staging.Get());
            return staging;
        }
        RHIRingBufferRef CreateRingBuffer(
            const RHIRingBufferDesc&) override
        {
            return {};
        }
        RHIMemoryStats GetMemoryStats() const override { return {}; }
        void BeginResourceGroup(const char*) override {}
        void EndResourceGroup() override {}
        const RHICapabilities& GetCapabilities() const override
        {
            return capabilities;
        }
        RHIBackendType GetBackendType() const override
        {
            return capabilities.backendType;
        }

        void CompleteLastSubmission()
        {
            ASSERT_NE(lastFence, nullptr);
            lastFence->Complete(lastSubmittedValue);
        }

        bool ShouldFailCreate()
        {
            ++createCallCount;
            return failCreateAt != 0 && createCallCount == failCreateAt;
        }

        RHICapabilities capabilities;
        std::vector<RHIFenceRef> fences;
        std::vector<RHICommandContextRef> commandContexts;
        std::vector<RHIBufferDesc> createdBufferDescs;
        std::vector<std::shared_ptr<DestructionState>> resourceBufferStates;
        FakeFence* lastFence = nullptr;
        uint64 lastSubmittedValue = 0;
        uint32 submitCount = 0;
        uint32 waitIdleCount = 0;
        uint32 createCallCount = 0;
        uint32 failCreateAt = 0;
        bool failContextCreation = false;
        bool failStagingCreation = false;
        bool failSubmit = false;
        bool failNextBufferMappedWriteCommit = false;
        bool failNextStagingCommit = false;
        uint32 failStagingCommitAtCreation = 0;
        uint32 stagingCreateCount = 0;
        uint32 memoryQueries = 0;
        uint64 textureRequirement = 0;
        uint64 bufferRequirement = 0;
        uint64 stagingPadding = 0;
        bool throwOnStaging = false;
        bool inspectStaging = false;
        std::vector<RHIStagingBufferRef> inspectedStaging;
        RHIStagingBufferRef lastStagingOwner;
        FakeStagingBuffer* lastStaging = nullptr;
    };

    ResourceUploadRequestCreateInfo MakeMeshInfo(
        AssetId assetId,
        RenderResourceHandle handle,
        bool withNormal = false)
    {
        MeshUploadPayload payload;
        payload.createInfo.vertexCount = 3;
        payload.createInfo.boundsMin = Vec3(-1.0f);
        payload.createInfo.boundsMax = Vec3(1.0f);
        payload.bytes.resize(withNormal ? 72U : 36U, 7U);
        payload.positionRange = UploadByteRange{0, 36, 12};
        if (withNormal)
        {
            payload.normalRange = UploadByteRange{36, 36, 12};
        }

        ResourceUploadRequestCreateInfo info;
        info.sequence = assetId.value;
        info.assetId = assetId;
        info.handle = handle;
        info.kind = RenderResourceKind::Mesh;
        info.payload = std::move(payload);
        info.declaredPayloadBytes = withNormal ? 72 : 36;
        return info;
    }

    ResourceUploadRequestCreateInfo MakeTextureInfo(
        AssetId assetId,
        RenderResourceHandle handle)
    {
        TextureUploadPayload payload;
        payload.createInfo.width = 1;
        payload.createInfo.height = 1;
        payload.createInfo.depth = 1;
        payload.createInfo.mipLevels = 1;
        payload.createInfo.arrayLayers = 1;
        payload.createInfo.format = TextureUploadFormat::RGBA8;
        payload.bytes = {1, 2, 3, 4};
        payload.subresources.push_back(
            TextureUploadSubresource{UploadByteRange{0, 4, 0},
                                     0,
                                     0,
                                     4,
                                     4});

        ResourceUploadRequestCreateInfo info;
        info.sequence = assetId.value;
        info.assetId = assetId;
        info.handle = handle;
        info.kind = RenderResourceKind::Texture;
        info.payload = std::move(payload);
        info.declaredPayloadBytes =
            4 + static_cast<uint64>(sizeof(TextureUploadSubresource));
        return info;
    }

    ResourceUploadRequestCreateInfo MakeMaterialInfo(
        AssetId assetId,
        RenderResourceHandle handle,
        const std::vector<RenderResourceHandle>& textures,
        const MaterialStaticDescriptor& staticDescriptor = {})
    {
        MaterialUploadPayload payload;
        payload.staticDescriptor = staticDescriptor;
        for (size_t index = 0; index < textures.size(); ++index)
        {
            MaterialUploadTextureBinding binding;
            binding.slot = index == 0
                               ? MaterialUploadTextureSlot::BaseColor
                               : MaterialUploadTextureSlot::Normal;
            binding.texture = textures[index];
            payload.textureBindings.push_back(binding);
            payload.sourceData.textureFlags |=
                1U << static_cast<uint32>(binding.slot);
            payload.staticDescriptor.featureMask |=
                1ull << static_cast<uint32>(binding.slot);
        }

        ResourceUploadRequestCreateInfo info;
        info.sequence = assetId.value;
        info.assetId = assetId;
        info.handle = handle;
        info.kind = RenderResourceKind::Material;
        info.payload = std::move(payload);
        info.dependencies = textures;
        info.declaredPayloadBytes =
            static_cast<uint64>(textures.size()) *
            (sizeof(MaterialUploadTextureBinding) +
             sizeof(RenderResourceHandle));
        return info;
    }

    class RenderResourceRuntimeFixture : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            RenderTransportConfig config;
            config.statusSlotCapacity = 1024;
            gateway = std::make_unique<RenderResourceGateway>(config);
            ASSERT_TRUE(tracker.Initialize(&device));
            ASSERT_TRUE(retirement.Initialize(&tracker));
            ASSERT_TRUE(registry.Initialize(&gateway->GetStatusTable(),
                                            &retirement));
            ASSERT_TRUE(processor.Initialize(&device,
                                             &gateway->GetStatusTable(),
                                             &registry,
                                             &tracker));
        }

        void TearDown() override
        {
            device.WaitIdle();
            static_cast<void>(processor.PollCompletion());
            processor.Shutdown();
            static_cast<void>(retirement.Poll());
            registry.Shutdown();
            static_cast<void>(retirement.ForceDeviceLostTeardown());
            tracker.Shutdown();
            gateway.reset();
        }

        RenderResourceHandle Reserve(AssetId asset,
                                     RenderResourceKind kind)
        {
            const RenderResourceReserveResult reserved =
                gateway->ReserveResource(asset, kind);
            EXPECT_EQ(reserved.code, RenderResourceReserveCode::Reserved);
            return reserved.handle;
        }

        ResourceUploadRequestRef CreateAndQueue(
            ResourceUploadRequestCreateInfo info)
        {
            const ResourceUploadRequestCreateResult created =
                ResourceUploadRequest::Create(std::move(info));
            EXPECT_EQ(created.code, ResourceUploadRequestCreateCode::Created);
            EXPECT_NE(created.request, nullptr);
            if (created.request)
            {
                EXPECT_EQ(gateway->TryEnqueueUpload(created.request).code,
                          RenderUploadEnqueueCode::Accepted);
            }
            return created.request;
        }

        RenderUploadProcessCode DequeueAndProcess()
        {
            ResourceUploadRequestRef dequeued = gateway->TryDequeueUpload();
            EXPECT_NE(dequeued, nullptr);
            return processor.ProcessUpload(std::move(dequeued));
        }

        void CompleteAndPoll()
        {
            device.CompleteLastSubmission();
            EXPECT_NE(processor.PollCompletion(), GPUCompletionStatus::Pending);
        }

        FakeDevice device;
        RenderSubmissionTracker tracker;
        RenderRetirementQueue retirement;
        RenderRetirementQueue unboundRetirement;
        RenderResourceRegistry registry;
        RenderUploadProcessor processor;
        std::unique_ptr<RenderResourceGateway> gateway;
    };

    ResourceUploadRequestCreateInfo MakeVirtualMeshInfo(
        AssetId asset, RenderResourceHandle handle, uint64 generation)
    {
        auto info = MakeMeshInfo(asset, handle);
        auto& mesh = std::get<MeshUploadPayload>(info.payload);
        const std::array<float32, 9> positions{0,0,0, 1,0,0, 0,1,0};
        const std::array<uint32, 3> indices{0,1,2};
        mesh.createInfo.indexCount = 3;
        mesh.submeshes.push_back({0, 3, 0});
        mesh.indexRange = {36, 12, 4};
        mesh.bytes.resize(48);
        std::memcpy(mesh.bytes.data(), positions.data(), sizeof(positions));
        std::memcpy(mesh.bytes.data() + 36, indices.data(), sizeof(indices));
        if (generation)
        {
            info.schemaVersion = RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_VERSION_V6;
            auto& vg = mesh.virtualGeometry.emplace();
            vg.modelDigest[0] = 1;
            vg.meshDigest[0] = 2;
            vg.directoryDigest[0] = 3;
            vg.streamGeneration = generation;
            vg.meshIndex = 2;
            vg.materialId = 0;
            vg.firstPage = 7;
            vg.pageCount = 1;
            vg.leaves = {48, 32, 32};
            vg.triangles = {80, 16, 16};
            const VirtualGeometryUploadLeaf leaf{{}, 1, {1,1,0}, 7};
            const VirtualGeometryUploadTriangle face{indices, 0};
            mesh.bytes.resize(96);
            std::memcpy(mesh.bytes.data() + 48, &leaf, sizeof(leaf));
            std::memcpy(mesh.bytes.data() + 80, &face, sizeof(face));
        }
        info.declaredPayloadBytes = mesh.bytes.size() + sizeof(MeshUploadSubmesh);
        return info;
    }

    TEST_F(RenderResourceRuntimeFixture, VirtualGeometryUploadsExactPairWithOneBudgetAndRetirement)
    {
        auto budget = std::make_shared<RenderWorkBudget>(RenderWorkBudgetLimits{.device = 352});
        processor.SetWorkBudget(budget);
        device.bufferRequirement = 64;
        device.capabilities.supportsRaytracing = true;
        device.inspectStaging = true;
        const AssetId asset{961};
        const auto handle = Reserve(asset, RenderResourceKind::Mesh);
        const auto owner = CreateAndQueue(MakeVirtualMeshInfo(asset, handle, 11));
        ASSERT_TRUE(owner);
        const auto& payload = std::get<MeshUploadPayload>(owner->GetPayload());
        auto admission = processor.PrepareUpload(*owner);
        ASSERT_EQ(admission.result, RenderBudgetResult::Accepted);
        EXPECT_EQ(admission.GetDeviceBytes(), 256u);
        EXPECT_EQ(admission.GetStagingBytes(), 96u);
        ASSERT_EQ(processor.ProcessBudgetedUpload(gateway->TryDequeueUpload(), std::move(admission)),
                  RenderUploadProcessCode::Accepted);
        EXPECT_EQ(budget->GetSnapshot().peakDevice, 352u);
        EXPECT_EQ(processor.PollCompletion(), GPUCompletionStatus::Pending);
        EXPECT_FALSE(registry.ResolveVirtualGeometryBuffers(handle));
        ASSERT_EQ(device.createdBufferDescs.size(), 4u);
        ASSERT_EQ(device.inspectedStaging.size(), 4u);
        ASSERT_FALSE(device.commandContexts.empty());
        const auto* context = static_cast<const FakeCommandContext*>(device.commandContexts.front().Get());
        ASSERT_EQ(context->bufferCopies.size(), 4u);
        const std::array<UploadByteRange, 4> ranges{
            payload.positionRange, payload.indexRange, payload.virtualGeometry->leaves, payload.virtualGeometry->triangles};
        for (size_t i = 0; i < ranges.size(); ++i)
        {
            SCOPED_TRACE(i);
            const auto& range = ranges[i];
            const auto& desc = device.createdBufferDescs[i];
            const auto& copy = context->bufferCopies[i];
            const auto* staging = static_cast<const FakeStagingBuffer*>(device.inspectedStaging[i].Get());
            ASSERT_EQ(staging->GetStorage().size(), range.size);
            EXPECT_EQ(std::memcmp(staging->GetStorage().data(), payload.bytes.data() + range.offset, range.size), 0);
            EXPECT_EQ(copy.source, staging->GetBuffer());
            EXPECT_EQ(copy.sourceOffset, 0u);
            EXPECT_EQ(copy.destinationOffset, 0u);
            EXPECT_EQ(copy.size, range.size);
            EXPECT_EQ(desc.size, range.size);
            EXPECT_EQ(desc.stride, range.stride);
            EXPECT_EQ(desc.memoryType, RHIMemoryType::Default);
            if (i < 2)
            {
                EXPECT_TRUE(HasFlag(desc.usage, RHIBufferUsage::AccelerationStructureInput));
                EXPECT_TRUE(HasFlag(desc.usage, RHIBufferUsage::DeviceAddress));
            }
            else
            {
                EXPECT_EQ(desc.usage, RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource | RHIBufferUsage::CopyDst);
            }
        }
        device.inspectedStaging.clear();
        CompleteAndPoll();
        const auto pair = registry.ResolveVirtualGeometryBuffers(handle);
        ASSERT_TRUE(pair);
        const auto raster = registry.ResolveMeshBuffers(handle);
        ASSERT_TRUE(raster.isResident);
        EXPECT_EQ(raster.positionBuffer, context->bufferCopies[0].destination);
        EXPECT_EQ(raster.indexBuffer, context->bufferCopies[1].destination);
        EXPECT_EQ(pair->leaves, context->bufferCopies[2].destination);
        EXPECT_EQ(pair->triangles, context->bufferCopies[3].destination);
        EXPECT_NE(pair->leaves->GetResourceInstanceId(), pair->triangles->GetResourceInstanceId());
        EXPECT_EQ(pair->metadata.streamGeneration, 11u);
        EXPECT_EQ(pair->metadata.firstPage, 7u);
        EXPECT_EQ(pair->metadata.materialId, 0u);
        EXPECT_EQ(pair->metadata.directoryDigest, payload.virtualGeometry->directoryDigest);
        const auto finalAccess = MakeRHIBufferAccessSnapshot(RHIResourceState::Common);
        EXPECT_EQ(pair->leavesAccess, finalAccess);
        EXPECT_EQ(pair->trianglesAccess, finalAccess);
        EXPECT_EQ(registry.GetStats().usedMemory, 96u);
        EXPECT_EQ(budget->GetSnapshot().used, (RenderWorkBytes{.resident = 256}));
        ASSERT_EQ(gateway->RequestRelease(handle).code, RenderReleaseCode::Accepted);
        EXPECT_FALSE(registry.ResolveVirtualGeometryBuffers(handle));
        processor.ProcessRelease(gateway->TryDequeueRelease());
        EXPECT_EQ(retirement.GetDiagnostics().entryCount, 4u);
        EXPECT_EQ(budget->GetSnapshot().used.retiring, 256u);
        static_cast<void>(retirement.Poll());
        EXPECT_EQ(budget->GetSnapshot().used, RenderWorkBytes{});
        for (const auto& state : device.resourceBufferStates) EXPECT_TRUE(state->destroyed);
        const AssetId nextAsset{962};
        const auto next = Reserve(nextAsset, RenderResourceKind::Mesh);
        ASSERT_EQ(next.slot, handle.slot);
        ASSERT_NE(next.generation, handle.generation);
        ASSERT_TRUE(CreateAndQueue(MakeVirtualMeshInfo(nextAsset, next, 12)));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        EXPECT_FALSE(registry.ResolveVirtualGeometryBuffers(handle));
        EXPECT_TRUE(registry.ResolveVirtualGeometryBuffers(next));
    }

    TEST_F(RenderResourceRuntimeFixture, VirtualGeometryBudgetRejectsPairWhileUnselectedMeshStillFits)
    {
        processor.SetWorkBudget(std::make_shared<RenderWorkBudget>(RenderWorkBudgetLimits{.device = 351}));
        device.bufferRequirement = 64;
        const AssetId first{963}, second{964};
        const auto rejected = Reserve(first, RenderResourceKind::Mesh);
        ASSERT_TRUE(CreateAndQueue(MakeVirtualMeshInfo(first, rejected, 3)));
        EXPECT_EQ(DequeueAndProcess(), RenderUploadProcessCode::BudgetExceeded);
        EXPECT_FALSE(registry.ResolveVirtualGeometryBuffers(rejected));
        EXPECT_TRUE(device.createdBufferDescs.empty());
        const auto ordinary = Reserve(second, RenderResourceKind::Mesh);
        ASSERT_TRUE(CreateAndQueue(MakeVirtualMeshInfo(second, ordinary, 0)));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        EXPECT_TRUE(registry.ResolveMeshBuffers(ordinary).isResident);
        EXPECT_FALSE(registry.ResolveVirtualGeometryBuffers(ordinary));
        EXPECT_EQ(device.createdBufferDescs.size(), 2u);
        EXPECT_EQ(registry.GetCommittedDeviceBytes(ordinary), 128u);
    }

    TEST_F(RenderResourceRuntimeFixture, CookedRasterOrderNeverAliasesMaterialHandles)
    {
        const AssetId left{1740}, right{1741};
        const auto a = Reserve(left, RenderResourceKind::Material);
        const auto b = Reserve(right, RenderResourceKind::Material);
        ASSERT_NE(a, b);
        auto first = MakeMaterialInfo(left, a, {});
        auto second = MakeMaterialInfo(right, b, {});
        constexpr uint64 order = 0x148602567a01431dull;
        std::get<MaterialUploadPayload>(first.payload).cookedRasterOrderKey = order;
        std::get<MaterialUploadPayload>(second.payload).cookedRasterOrderKey = order;
        ASSERT_TRUE(CreateAndQueue(std::move(first)));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        EXPECT_EQ(registry.GetRasterOrderKey(a), left.value);
        EXPECT_EQ(registry.GetCookedRasterOrderKey(a), 0u);
        CompleteAndPoll();
        ASSERT_TRUE(CreateAndQueue(std::move(second)));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();

        ASSERT_NE(registry.ResolveMaterial(a), nullptr);
        ASSERT_NE(registry.ResolveMaterial(b), nullptr);
        EXPECT_NE(registry.ResolveMaterial(a), registry.ResolveMaterial(b));
        EXPECT_EQ(registry.GetExactAssetId(a), left);
        EXPECT_EQ(registry.GetExactAssetId(b), right);
        EXPECT_EQ(registry.GetRasterOrderKey(a), order);
        EXPECT_EQ(registry.GetCookedRasterOrderKey(a), order);
        EXPECT_EQ(registry.GetRasterOrderKey(b), order);
        auto stale = a;
        ++stale.generation;
        EXPECT_EQ(registry.GetRasterOrderKey(stale), 0u);
        EXPECT_EQ(registry.GetCookedRasterOrderKey(stale), 0u);
        EXPECT_EQ(registry.GetRasterOrderKey({}), 0u);

        ASSERT_EQ(gateway->RequestRelease(a).code, RenderReleaseCode::Accepted);
        processor.ProcessRelease(gateway->TryDequeueRelease());
        static_cast<void>(retirement.Poll());
        EXPECT_EQ(registry.GetRasterOrderKey(a), 0u);
        EXPECT_EQ(registry.GetRasterOrderKey(b), order);
    }

    TEST_F(RenderResourceRuntimeFixture, VirtualGeometryReplacementNeverPublishesPartialStreams)
    {
        const AssetId asset{965};
        const auto handle = Reserve(asset, RenderResourceKind::Mesh);
        auto initial = MakeVirtualMeshInfo(asset, handle, 4);
        std::get<MeshUploadPayload>(initial.payload).cookedRasterOrderKey = 7004;
        ASSERT_TRUE(CreateAndQueue(std::move(initial)));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        const auto first = registry.ResolveVirtualGeometryBuffers(handle);
        ASSERT_TRUE(first);
        const auto initialRevision = registry.GetContentRevision(handle);
        const auto replace = [&](uint64 revision, uint64 generation)
        {
            auto update = MakeVirtualMeshInfo(asset, handle, generation);
            std::get<MeshUploadPayload>(update.payload).cookedRasterOrderKey =
                generation ? 7000 + generation : 0;
            update.operation = RenderResourceContentOperation::Replace;
            update.sourceRevision = revision;
            update.sequence += revision;
            return CreateAndQueue(std::move(update));
        };
        const auto verifyInitial = [&]()
        {
            const auto current = registry.ResolveVirtualGeometryBuffers(handle);
            ASSERT_TRUE(current);
            EXPECT_EQ(current->metadata.streamGeneration, 4u);
            EXPECT_EQ(registry.GetExactAssetId(handle), asset);
            EXPECT_EQ(registry.GetRasterOrderKey(handle), 7004u);
            EXPECT_EQ(current->leaves, first->leaves);
            EXPECT_EQ(current->triangles, first->triangles);
            EXPECT_EQ(registry.GetContentRevision(handle), initialRevision);
        };
        // Fail the final staging commit, after the leaf copy was recorded.
        device.failStagingCommitAtCreation = device.stagingCreateCount + 4;
        ASSERT_TRUE(replace(1, 5));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::ResourceCreationFailed);
        ASSERT_NO_FATAL_FAILURE(verifyInitial());
        EXPECT_EQ(device.submitCount, 1u);
        static_cast<void>(retirement.Poll());

        ASSERT_TRUE(replace(2, 6));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        ASSERT_NO_FATAL_FAILURE(verifyInitial());
        CompleteAndPoll();
        const auto current = registry.ResolveVirtualGeometryBuffers(handle);
        ASSERT_TRUE(current);
        EXPECT_NE(current->leaves, first->leaves);
        EXPECT_NE(current->triangles, first->triangles);
        EXPECT_EQ(current->metadata.streamGeneration, 6u);
        EXPECT_EQ(registry.GetRasterOrderKey(handle), 7006u);
        EXPECT_EQ(registry.GetCommittedSourceRevision(handle), 2u);
        EXPECT_GT(registry.GetContentRevision(handle), initialRevision);
        ASSERT_TRUE(replace(3, 0));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        EXPECT_TRUE(registry.ResolveVirtualGeometryBuffers(handle));
        CompleteAndPoll();
        EXPECT_FALSE(registry.ResolveVirtualGeometryBuffers(handle));
        EXPECT_TRUE(registry.ResolveMeshBuffers(handle).isResident);
        EXPECT_EQ(registry.GetRasterOrderKey(handle), asset.value);
    }

    TEST_F(RenderResourceRuntimeFixture, VirtualGeometryRejectsPartialAndMalformedDevicePairs)
    {
        using Semantic = RenderMeshBufferSemantic;
        using State = RenderResourcePublicState;
        using Writer = RenderStatusWriter;
        const AssetId asset{966};
        const auto handle = Reserve(asset, RenderResourceKind::Mesh);
        const auto transition = [&](State before, State after, Writer writer)
        {
            return gateway->GetStatusTable().CompareExchange(
                handle, {handle.generation, before}, {handle.generation, after}, writer);
        };
        ASSERT_TRUE(transition(State::Reserved, State::UploadQueued, Writer::Update));
        ASSERT_TRUE(transition(State::UploadQueued, State::Uploading, Writer::Render));
        ASSERT_TRUE(registry.BeginPending(handle, RenderResourceKind::Mesh, {}, asset));
        auto info = MakeVirtualMeshInfo(asset, handle, 8);
        auto& payload = std::get<MeshUploadPayload>(info.payload);
        payload.virtualGeometry->triangles.offset -= 4;
        EXPECT_FALSE(registry.SetPendingMeshMetadata(handle, payload));
        payload.virtualGeometry->triangles.offset += 4;
        ASSERT_TRUE(registry.SetPendingMeshMetadata(handle, payload));
        const auto buffer = [&](uint32 bytes, uint32 stride, RHIBufferUsage usage)
        {
            RHIBufferDesc desc;
            desc.size = bytes;
            desc.stride = stride;
            desc.memoryType = RHIMemoryType::Default;
            desc.usage = usage | RHIBufferUsage::CopyDst;
            return device.CreateBuffer(desc);
        };
        const auto usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        ASSERT_TRUE(registry.AddPendingMeshBuffer(handle, Semantic::Position, buffer(36, 12, RHIBufferUsage::Vertex), 36));
        ASSERT_TRUE(registry.AddPendingMeshBuffer(handle, Semantic::Index, buffer(12, 4, RHIBufferUsage::Index), 12));
        EXPECT_FALSE(registry.AddPendingMeshBuffer(handle, Semantic::VirtualGeometryLeaves, buffer(32, 16, usage), 32));
        EXPECT_FALSE(registry.AddPendingMeshBuffer(handle, Semantic::VirtualGeometryLeaves, buffer(64, 32, usage), 32));
        EXPECT_FALSE(registry.AddPendingMeshBuffer(handle, Semantic::VirtualGeometryLeaves,
            buffer(32, 32, usage | RHIBufferUsage::AccelerationStructureInput), 32));
        const auto leaves = buffer(32, 32, usage);
        EXPECT_FALSE(registry.AddPendingMeshBuffer(handle, Semantic::VirtualGeometryLeaves, leaves, 32,
            MakeRHIBufferAccessSnapshot(RHIResourceState::CopyDest)));
        ASSERT_TRUE(registry.AddPendingMeshBuffer(handle, Semantic::VirtualGeometryLeaves, leaves, 32));
        EXPECT_FALSE(registry.AddPendingMeshBuffer(handle, Semantic::VirtualGeometryTriangles, leaves, 16));
        EXPECT_FALSE(registry.Commit(handle)); // No submission and no face stream.
        auto context = device.CreateCommandContext(RHICommandQueueType::Graphics);
        ASSERT_TRUE(context);
        context->Begin();
        context->End();
        GPUCompletionToken submitted;
        ASSERT_TRUE(InsertGPUCompletionPoint(submitted, tracker.Submit(context.Get())));
        ASSERT_TRUE(registry.SetPendingCompletion(handle, submitted));
        device.CompleteLastSubmission();
        ASSERT_EQ(tracker.Query(submitted), GPUCompletionStatus::Completed);
        EXPECT_FALSE(registry.AddPendingMeshBuffer(handle, Semantic::VirtualGeometryTriangles, buffer(16, 16, usage), 16));
        EXPECT_FALSE(registry.Commit(handle)); // Completion cannot legitimize a missing stream.
        EXPECT_FALSE(registry.ResolveVirtualGeometryBuffers(handle));
        ASSERT_TRUE(registry.RetirePending(handle));
    }

    TEST_F(RenderResourceRuntimeFixture, UnbudgetedUploadDoesNotQueryResourceFootprints)
    {
        const AssetId asset{601};
        const auto handle = Reserve(asset, RenderResourceKind::Texture);
        const auto owner = CreateAndQueue(MakeTextureInfo(asset, handle));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        EXPECT_EQ(device.memoryQueries, 0u);
        EXPECT_EQ(processor.GetStats().queriedDeviceUploads, 0u);
        EXPECT_EQ(processor.GetStats().estimatedDeviceUploads, 0u);
        EXPECT_EQ(owner.use_count(), 1L);
    }

    TEST_F(RenderResourceRuntimeFixture, BudgetBusyLeavesHeadAndRollsBackPartialAdmission)
    {
        auto budget = std::make_shared<RenderWorkBudget>(RenderWorkBudgetLimits{.device = 200});
        processor.SetWorkBudget(budget);
        device.bufferRequirement = 64;
        RenderWorkLease competing;
        ASSERT_EQ(budget->TryAcquire(RenderWorkClass::Shadow, {.resident = 1}, competing),
                  RenderBudgetResult::Accepted);
        const AssetId asset{602};
        const auto handle = Reserve(asset, RenderResourceKind::Mesh);
        const auto owner = CreateAndQueue(MakeMeshInfo(asset, handle, true));
        auto busy = processor.PrepareUpload(*owner);
        EXPECT_EQ(busy.result, RenderBudgetResult::Busy);
        EXPECT_EQ(budget->GetSnapshot().used, competing.GetBytes());
        EXPECT_EQ(gateway->PeekUpload().get(), owner.get());
        EXPECT_EQ(gateway->QueryResourceStatus(handle).state, RenderResourcePublicState::UploadQueued);
        EXPECT_EQ(device.createCallCount, 0u);
        EXPECT_TRUE(device.commandContexts.empty());
        competing.Reset();
        auto ready = processor.PrepareUpload(*owner);
        ASSERT_EQ(ready.result, RenderBudgetResult::Accepted);
        EXPECT_EQ(ready.GetDeviceBytes(), 128u);
        EXPECT_EQ(ready.GetStagingBytes(), 72u);
        EXPECT_FALSE(ready.IsDeviceSizeEstimated());
        ASSERT_EQ(processor.ProcessBudgetedUpload(gateway->TryDequeueUpload(), std::move(ready)),
                  RenderUploadProcessCode::Accepted);
        EXPECT_EQ(processor.GetStats().queriedDeviceUploads, 1u);
        const auto active = budget->GetSnapshot();
        EXPECT_EQ(active.byClass[static_cast<size_t>(RenderWorkClass::Geometry)], active.used);
        EXPECT_EQ(active.peakDevice, 200u);
        EXPECT_EQ(active.activeLeases, 2u);
        EXPECT_EQ(processor.PollCompletion(), GPUCompletionStatus::Pending);
        EXPECT_EQ(budget->GetSnapshot().used.staging, 72u);
        CompleteAndPoll();
        EXPECT_EQ(owner.use_count(), 1L);
        EXPECT_EQ(budget->GetSnapshot().used, (RenderWorkBytes{.resident = 128}));
        EXPECT_EQ(registry.GetCommittedDeviceBytes(handle), 128u);
    }

    TEST_F(RenderResourceRuntimeFixture, BudgetUsesExpandedRgbAndRealStagingSize)
    {
        auto budget = std::make_shared<RenderWorkBudget>(RenderWorkBudgetLimits{.device = 276});
        processor.SetWorkBudget(budget);
        const AssetId asset{603};
        const auto handle = Reserve(asset, RenderResourceKind::Texture);
        auto info = MakeTextureInfo(asset, handle);
        auto& payload = std::get<TextureUploadPayload>(info.payload);
        payload.createInfo.format = TextureUploadFormat::RGB8;
        payload.bytes.resize(3);
        payload.subresources[0] = {UploadByteRange{0, 3, 0}, 0, 0, 3, 3};
        --info.declaredPayloadBytes;
        const auto owner = CreateAndQueue(std::move(info));
        auto admission = processor.PrepareUpload(*owner);
        ASSERT_EQ(admission.result, RenderBudgetResult::Accepted);
        EXPECT_TRUE(admission.IsDeviceSizeEstimated());
        EXPECT_EQ(admission.GetDeviceBytes(), 4u);
        EXPECT_EQ(admission.GetStagingBytes(), 256u);
        device.stagingPadding = 16;
        ASSERT_EQ(processor.ProcessBudgetedUpload(gateway->TryDequeueUpload(), std::move(admission)),
                  RenderUploadProcessCode::Accepted);
        EXPECT_EQ(budget->GetSnapshot().used.staging, 272u);
        EXPECT_EQ(budget->GetSnapshot().peakDevice, 276u);
        EXPECT_EQ(processor.GetStats().estimatedDeviceUploads, 1u);
        CompleteAndPoll();
        EXPECT_EQ(budget->GetSnapshot().used, (RenderWorkBytes{.resident = 4}));
    }

    TEST_F(RenderResourceRuntimeFixture, BudgetCountsCompressedMipsAndAlignedSliceOffsets)
    {
        auto budget = std::make_shared<RenderWorkBudget>();
        processor.SetWorkBudget(budget);
        const AssetId asset{604};
        const auto handle = Reserve(asset, RenderResourceKind::Texture);
        auto info = MakeTextureInfo(asset, handle);
        auto& payload = std::get<TextureUploadPayload>(info.payload);
        payload.createInfo.format = TextureUploadFormat::BC1;
        payload.createInfo.width = 8;
        payload.createInfo.height = 4;
        payload.createInfo.mipLevels = 2;
        payload.bytes.resize(24);
        payload.subresources = {{UploadByteRange{0, 16, 0}, 0, 0, 16, 16},
                                {UploadByteRange{16, 8, 0}, 1, 0, 8, 8}};
        info.declaredPayloadBytes = 24 + 2 * sizeof(TextureUploadSubresource);
        const auto owner = CreateAndQueue(std::move(info));
        auto admission = processor.PrepareUpload(*owner);
        ASSERT_EQ(admission.result, RenderBudgetResult::Accepted);
        EXPECT_EQ(admission.GetDeviceBytes(), 24u);
        EXPECT_EQ(admission.GetStagingBytes(), 768u);
        ASSERT_EQ(processor.ProcessBudgetedUpload(gateway->TryDequeueUpload(), std::move(admission)),
                  RenderUploadProcessCode::Accepted);
        ASSERT_NE(device.lastStaging, nullptr);
        EXPECT_EQ(device.lastStaging->GetSize(), 768u);
        CompleteAndPoll();
    }

    TEST_F(RenderResourceRuntimeFixture, BudgetMaterialChargesPaddedConstantsUntilCancellationCompletes)
    {
        auto budget = std::make_shared<RenderWorkBudget>();
        processor.SetWorkBudget(budget);
        const AssetId asset{605};
        const auto handle = Reserve(asset, RenderResourceKind::Material);
        const auto owner = CreateAndQueue(MakeMaterialInfo(asset, handle, {}));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        const auto active = budget->GetSnapshot();
        EXPECT_EQ(active.used.staging, sizeof(MaterialGPUConstants));
        EXPECT_EQ(active.used.resident, (sizeof(MaterialGPUConstants) + 255u) / 256u * 256u);
        EXPECT_EQ(active.byClass[static_cast<size_t>(RenderWorkClass::Texture)], active.used);
        ASSERT_EQ(gateway->RequestRelease(handle).code, RenderReleaseCode::Accepted);
        processor.ProcessRelease(gateway->TryDequeueRelease());
        EXPECT_EQ(budget->GetSnapshot().used, active.used);
        CompleteAndPoll();
        EXPECT_EQ(owner.use_count(), 1L);
        EXPECT_EQ(gateway->QueryResourceStatus(handle).state, RenderResourcePublicState::Released);
        EXPECT_EQ(budget->GetSnapshot().used.staging, 0u);
        EXPECT_EQ(retirement.Poll(), GPUCompletionStatus::Completed);
        EXPECT_EQ(budget->GetSnapshot().used, RenderWorkBytes{});
    }

    TEST_F(RenderResourceRuntimeFixture, BudgetRejectsImpossibleReplacementAndPreservesCommittedTexture)
    {
        auto budget = std::make_shared<RenderWorkBudget>(RenderWorkBudgetLimits{.device = 383});
        processor.SetWorkBudget(budget);
        device.textureRequirement = 64;
        const AssetId asset{606};
        const auto handle = Reserve(asset, RenderResourceKind::Texture);
        const auto initial = CreateAndQueue(MakeTextureInfo(asset, handle));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        const auto revision = registry.GetContentRevision(handle);
        ASSERT_NE(registry.ResolveTexture(handle), nullptr);
        const auto* prior = registry.ResolveTexture(handle)->texture.Get();
        auto replacement = MakeTextureInfo(asset, handle);
        ++replacement.sequence;
        replacement.operation = RenderResourceContentOperation::Replace;
        replacement.sourceRevision = 1;
        const auto next = CreateAndQueue(std::move(replacement));
        auto admission = processor.PrepareUpload(*next);
        ASSERT_EQ(admission.result, RenderBudgetResult::TooLarge);
        EXPECT_EQ(processor.ProcessBudgetedUpload(gateway->TryDequeueUpload(), std::move(admission)),
                  RenderUploadProcessCode::BudgetExceeded);
        const auto status = gateway->QueryResourceStatus(handle);
        EXPECT_EQ(status.failure, RenderResourceFailureCode::BudgetExceeded);
        EXPECT_EQ(status.state, RenderResourcePublicState::GPUReady);
        EXPECT_EQ(status.committedContentRevision, revision);
        EXPECT_EQ(registry.ResolveTexture(handle)->texture.Get(), prior);
        EXPECT_EQ(device.createCallCount, 1u);
        EXPECT_EQ(budget->GetSnapshot().used, (RenderWorkBytes{.resident = 64}));
        EXPECT_EQ(next.use_count(), 1L);
    }

    TEST_F(RenderResourceRuntimeFixture, BudgetMaterialDependencySeparatesPermanentAndTemporaryPressure)
    {
        constexpr uint64 textureBytes = 64;
        constexpr uint64 materialBytes = (sizeof(MaterialGPUConstants) + 255u) & ~uint64{255u};
        constexpr uint64 exact = textureBytes + materialBytes + sizeof(MaterialGPUConstants);
        auto budget = std::make_shared<RenderWorkBudget>(RenderWorkBudgetLimits{.device = exact - 1});
        processor.SetWorkBudget(budget);
        device.textureRequirement = textureBytes;
        const AssetId source{613};
        const auto texture = Reserve(source, RenderResourceKind::Texture);
        const auto image = CreateAndQueue(MakeTextureInfo(source, texture));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        ASSERT_EQ(registry.GetCommittedDeviceBytes(texture), textureBytes);

        const AssetId rejected{614};
        const auto failed = Reserve(rejected, RenderResourceKind::Material);
        const auto first = CreateAndQueue(MakeMaterialInfo(rejected, failed, {texture}));
        auto tooLarge = processor.PrepareUpload(*first);
        ASSERT_EQ(tooLarge.result, RenderBudgetResult::TooLarge);
        EXPECT_EQ(processor.ProcessBudgetedUpload(gateway->TryDequeueUpload(), std::move(tooLarge)),
                  RenderUploadProcessCode::BudgetExceeded);
        EXPECT_EQ(gateway->QueryResourceStatus(failed).failure, RenderResourceFailureCode::BudgetExceeded);
        EXPECT_EQ(gateway->GetRetainedUploadCount(), 0u);
        EXPECT_EQ(device.submitCount, 1u);
        EXPECT_EQ(budget->GetSnapshot().used.resident, textureBytes);

        budget->SetLimits({.device = exact});
        RenderWorkLease unrelated;
        ASSERT_EQ(budget->TryAcquire(RenderWorkClass::Shadow, {.resident = 1}, unrelated),
                  RenderBudgetResult::Accepted);
        const AssetId accepted{615};
        const auto material = Reserve(accepted, RenderResourceKind::Material);
        // Two actual bindings share a single required texture allocation.
        auto info = MakeMaterialInfo(accepted, material, {texture, texture});
        info.dependencies.pop_back();
        info.declaredPayloadBytes -= sizeof(RenderResourceHandle);
        const auto second = CreateAndQueue(std::move(info));
        ASSERT_TRUE(second);
        EXPECT_EQ(processor.PrepareUpload(*second).result, RenderBudgetResult::Busy);
        EXPECT_EQ(gateway->PeekUpload().get(), second.get());
        EXPECT_EQ(budget->GetSnapshot().used.resident, textureBytes + 1);
        unrelated.Reset();
        auto ready = processor.PrepareUpload(*second);
        ASSERT_EQ(ready.result, RenderBudgetResult::Accepted);
        ASSERT_EQ(processor.ProcessBudgetedUpload(gateway->TryDequeueUpload(), std::move(ready)),
                  RenderUploadProcessCode::Accepted);
        EXPECT_EQ(budget->GetSnapshot().peakDevice, exact);
        CompleteAndPoll();
        EXPECT_EQ(registry.GetCommittedDeviceBytes(material), materialBytes);
        ASSERT_NE(registry.ResolveMaterial(material), nullptr);
        EXPECT_EQ(registry.ResolveMaterial(material)->textureBindings.size(), 2u);
    }

    TEST_F(RenderResourceRuntimeFixture, BudgetMaterialReplacementIncludesOldAndNewButCountsTextureOnce)
    {
        constexpr uint64 materialBytes = (sizeof(MaterialGPUConstants) + 255u) & ~uint64{255u};
        constexpr uint64 exact = 64 + 2 * materialBytes + sizeof(MaterialGPUConstants);
        auto budget = std::make_shared<RenderWorkBudget>(RenderWorkBudgetLimits{.device = exact - 1});
        processor.SetWorkBudget(budget);
        device.textureRequirement = 64;
        const AssetId source{616};
        const auto texture = Reserve(source, RenderResourceKind::Texture);
        const auto image = CreateAndQueue(MakeTextureInfo(source, texture));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        const AssetId target{617};
        const auto material = Reserve(target, RenderResourceKind::Material);
        const auto first = CreateAndQueue(MakeMaterialInfo(target, material, {texture}));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        const auto revision = registry.GetContentRevision(material);
        const auto replace = [&](uint64 sourceRevision)
        {
            auto info = MakeMaterialInfo(target, material, {texture});
            info.sequence += sourceRevision;
            info.operation = RenderResourceContentOperation::Replace;
            info.sourceRevision = sourceRevision;
            return CreateAndQueue(std::move(info));
        };
        const auto rejected = replace(1);
        auto tooLarge = processor.PrepareUpload(*rejected);
        ASSERT_EQ(tooLarge.result, RenderBudgetResult::TooLarge);
        EXPECT_EQ(processor.ProcessBudgetedUpload(gateway->TryDequeueUpload(), std::move(tooLarge)),
                  RenderUploadProcessCode::BudgetExceeded);
        EXPECT_EQ(gateway->QueryResourceStatus(material).state, RenderResourcePublicState::GPUReady);
        EXPECT_EQ(registry.GetContentRevision(material), revision);
        EXPECT_EQ(device.submitCount, 2u);

        budget->SetLimits({.device = exact});
        const auto retry = replace(2);
        auto ready = processor.PrepareUpload(*retry);
        ASSERT_EQ(ready.result, RenderBudgetResult::Accepted);
        ASSERT_EQ(processor.ProcessBudgetedUpload(gateway->TryDequeueUpload(), std::move(ready)),
                  RenderUploadProcessCode::Accepted);
        EXPECT_EQ(budget->GetSnapshot().peakDevice, exact);
        CompleteAndPoll();
        EXPECT_NE(registry.GetContentRevision(material), revision);
        ASSERT_EQ(retirement.Poll(), GPUCompletionStatus::Completed);
        EXPECT_EQ(budget->GetSnapshot().used, (RenderWorkBytes{.resident = 64 + materialBytes}));

        // Destination + staging fits uint64 exactly. Even one required byte
        // more must fail permanently instead of wrapping into the retry path.
        budget->SetLimits({});
        device.bufferRequirement = (std::numeric_limits<uint64>::max)() - sizeof(MaterialGPUConstants);
        const auto overflow = replace(3);
        auto invalidSize = processor.PrepareUpload(*overflow);
        EXPECT_EQ(invalidSize.result, RenderBudgetResult::TooLarge);
        EXPECT_EQ(processor.ProcessBudgetedUpload(gateway->TryDequeueUpload(), std::move(invalidSize)),
                  RenderUploadProcessCode::BudgetExceeded);
        EXPECT_EQ(device.submitCount, 3u);
    }

    TEST_F(RenderResourceRuntimeFixture, RetirementFailureOnReadyReleaseIsTerminalAndRetainsOwnership)
    {
        ASSERT_TRUE(registry.Initialize(&gateway->GetStatusTable(), &unboundRetirement));
        auto budget = std::make_shared<RenderWorkBudget>();
        processor.SetWorkBudget(budget);
        const AssetId asset{618};
        const auto handle = Reserve(asset, RenderResourceKind::Mesh);
        const auto owner = CreateAndQueue(MakeMeshInfo(asset, handle));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        ASSERT_EQ(gateway->RequestRelease(handle).code, RenderReleaseCode::Accepted);
        processor.ProcessRelease(gateway->TryDequeueRelease());
        EXPECT_TRUE(processor.HasRetirementFailure());
        EXPECT_EQ(processor.PollCompletion(), GPUCompletionStatus::Lost);
        EXPECT_EQ(gateway->QueryResourceStatus(handle).state, RenderResourcePublicState::Evicting);
        EXPECT_EQ(registry.GetCommittedDeviceBytes(handle), 36u);
        EXPECT_FALSE(device.resourceBufferStates.front()->destroyed);
        processor.Shutdown();
        EXPECT_TRUE(processor.HasRetirementFailure());
        EXPECT_EQ(budget->GetSnapshot().used.resident, 36u);
        registry.Shutdown();
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
    }

    TEST_F(RenderResourceRuntimeFixture, RetirementFailureAfterDeferredReleaseRetainsItsCompletion)
    {
        ASSERT_TRUE(registry.Initialize(&gateway->GetStatusTable(), &unboundRetirement));
        const AssetId asset{619};
        const auto handle = Reserve(asset, RenderResourceKind::Mesh);
        const auto owner = CreateAndQueue(MakeMeshInfo(asset, handle));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        auto context = device.CreateCommandContext(RHICommandQueueType::Graphics);
        context->Begin();
        context->End();
        GPUCompletionToken pending;
        ASSERT_TRUE(InsertGPUCompletionPoint(pending, tracker.Submit(context.Get())));
        ASSERT_TRUE(registry.MergeLastUse(handle, pending));
        ASSERT_EQ(gateway->RequestRelease(handle).code, RenderReleaseCode::Accepted);
        processor.ProcessRelease(gateway->TryDequeueRelease());
        ASSERT_EQ(processor.PollCompletion(), GPUCompletionStatus::Pending);
        EXPECT_FALSE(processor.HasRetirementFailure());
        device.CompleteLastSubmission();
        EXPECT_EQ(processor.PollCompletion(), GPUCompletionStatus::Lost);
        EXPECT_TRUE(processor.HasRetirementFailure());
        EXPECT_TRUE(processor.HasPendingCompletionWork());
        EXPECT_FALSE(device.resourceBufferStates.front()->destroyed);
        EXPECT_EQ(gateway->QueryResourceStatus(handle).state, RenderResourcePublicState::Evicting);
    }

    TEST_F(RenderResourceRuntimeFixture, RetirementFailureOnPartialUploadPreservesRequestAndDeviceLease)
    {
        ASSERT_TRUE(registry.Initialize(&gateway->GetStatusTable(), &unboundRetirement));
        auto budget = std::make_shared<RenderWorkBudget>();
        processor.SetWorkBudget(budget);
        const AssetId asset{620};
        const auto handle = Reserve(asset, RenderResourceKind::Mesh);
        const auto owner = CreateAndQueue(MakeMeshInfo(asset, handle));
        device.failStagingCreation = true;
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::RetirementFailed);
        EXPECT_TRUE(processor.HasRetirementFailure());
        EXPECT_EQ(device.submitCount, 0u);
        EXPECT_EQ(gateway->QueryResourceStatus(handle).state, RenderResourcePublicState::Uploading);
        EXPECT_TRUE(registry.HasPending(handle));
        EXPECT_FALSE(device.resourceBufferStates.front()->destroyed);
        EXPECT_EQ(budget->GetSnapshot().used, (RenderWorkBytes{.resident = 36}));
        EXPECT_GT(owner.use_count(), 1L);
        processor.ShutdownDeviceLost();
        EXPECT_EQ(owner.use_count(), 1L);
        EXPECT_EQ(budget->GetSnapshot().used.resident, 36u);
        registry.Shutdown();
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
    }

    TEST_F(RenderResourceRuntimeFixture, RetirementFailureOnCancelledReplacementKeepsBothGenerations)
    {
        ASSERT_TRUE(registry.Initialize(&gateway->GetStatusTable(), &unboundRetirement));
        auto budget = std::make_shared<RenderWorkBudget>();
        processor.SetWorkBudget(budget);
        const AssetId asset{621};
        const auto handle = Reserve(asset, RenderResourceKind::Mesh);
        const auto owner = CreateAndQueue(MakeMeshInfo(asset, handle));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        const uint64 prior = registry.GetContentRevision(handle);
        auto info = MakeMeshInfo(asset, handle, true);
        ++info.sequence;
        info.operation = RenderResourceContentOperation::Replace;
        info.sourceRevision = 1;
        const auto next = CreateAndQueue(std::move(info));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        ASSERT_EQ(gateway->RequestRelease(handle).code, RenderReleaseCode::Accepted);
        processor.ProcessRelease(gateway->TryDequeueRelease());
        device.CompleteLastSubmission();
        EXPECT_EQ(processor.PollCompletion(), GPUCompletionStatus::Lost);
        EXPECT_TRUE(processor.HasRetirementFailure());
        EXPECT_EQ(gateway->QueryResourceStatus(handle).state, RenderResourcePublicState::Evicting);
        EXPECT_EQ(registry.GetContentRevision(handle), prior);
        EXPECT_EQ(registry.GetCommittedDeviceBytes(handle), 36u);
        EXPECT_TRUE(registry.HasPending(handle));
        EXPECT_EQ(budget->GetSnapshot().used.resident, 108u);
        EXPECT_EQ(budget->GetSnapshot().used.retiring, 0u);
        EXPECT_EQ(processor.GetInFlightCount(), 1u);
        processor.Shutdown();
        EXPECT_EQ(processor.GetInFlightCount(), 0u);
        EXPECT_EQ(budget->GetSnapshot().used, (RenderWorkBytes{.resident = 108}));
    }

    TEST_F(RenderResourceRuntimeFixture, BudgetRejectsMismatchedPayloadAndInvalidatedAdmission)
    {
        auto budget = std::make_shared<RenderWorkBudget>();
        processor.SetWorkBudget(budget);
        for (uint64 id : {607u, 608u})
        {
            const AssetId asset{id};
            const auto handle = Reserve(asset, RenderResourceKind::Mesh);
            const auto owner = CreateAndQueue(MakeMeshInfo(asset, handle, true));
            const auto other = ResourceUploadRequest::Create(MakeMeshInfo(asset, handle));
            ASSERT_TRUE(other.request);
            auto admission = processor.PrepareUpload(id == 607 ? *other.request : *owner);
            ASSERT_EQ(admission.result, RenderBudgetResult::Accepted);
            if (id == 608)
                budget->Invalidate();
            EXPECT_EQ(processor.ProcessBudgetedUpload(gateway->TryDequeueUpload(), std::move(admission)),
                      RenderUploadProcessCode::BudgetExceeded);
            EXPECT_EQ(device.createCallCount, 0u);
            EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
            EXPECT_EQ(gateway->QueryResourceStatus(handle).state, RenderResourcePublicState::Failed);
        }
    }

    TEST_F(RenderResourceRuntimeFixture, BudgetRollsBackOverflowAllocationExceptionsAndLateGrowth)
    {
        auto budget = std::make_shared<RenderWorkBudget>(RenderWorkBudgetLimits{.device = 144});
        processor.SetWorkBudget(budget);
        for (uint64 id : {609u, 610u, 611u, 612u})
        {
            const AssetId asset{id};
            const auto handle = Reserve(asset, RenderResourceKind::Mesh);
            const auto owner = CreateAndQueue(MakeMeshInfo(asset, handle, true));
            device.bufferRequirement = id == 609 ? (std::numeric_limits<uint64>::max)() - 1 : 0;
            device.throwOnStaging = id == 610;
            device.stagingPadding = id == 611 ? 1 : 0;
            device.failSubmit = id == 612;
            const auto code = DequeueAndProcess();
            EXPECT_EQ(code, id == 610 ? RenderUploadProcessCode::ResourceCreationFailed :
                            id == 612 ? RenderUploadProcessCode::SubmissionFailed :
                                        RenderUploadProcessCode::BudgetExceeded);
            EXPECT_EQ(device.submitCount, id == 612 ? 1u : 0u);
            EXPECT_EQ(owner.use_count(), 1L);
            EXPECT_EQ(gateway->QueryResourceStatus(handle).state, RenderResourcePublicState::Failed);
            EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
            EXPECT_FALSE(registry.HasPending(handle));
        }
    }

    TEST_F(RenderResourceRuntimeFixture,
         LegacyImmediateCommitFailureDoesNotPublishBuffer)
    {
        device.capabilities.backendType = RHIBackendType::DX11;
        ASSERT_TRUE(processor.InitializeLegacy(&device, &tracker));

        const std::array<uint32, 4> source = {1U, 2U, 3U, 4U};
        GPUUploadBufferDesc desc;
        desc.size = sizeof(source);
        desc.usage = RHIBufferUsage::Vertex;
        desc.stride = sizeof(uint32);
        device.failNextBufferMappedWriteCommit = true;

        const GPUUploadBufferResult result =
            processor.UploadLegacyBufferDataWithResult(
                desc, source.data(), sizeof(source));
        EXPECT_FALSE(result.succeeded);
        EXPECT_EQ(result.failureReason, GPUUploadFailureReason::CopyFailed);
        EXPECT_EQ(result.resource.Get(), nullptr);
        EXPECT_EQ(processor.GetLegacyStats().bufferUploadCount, 0U);
        EXPECT_EQ(processor.GetLegacyStats().immediateUploadCount, 0U);
        EXPECT_EQ(processor.GetLegacyStats().uploadedBytes, 0U);
        EXPECT_EQ(processor.GetLegacyStats().failedUploadCount, 1U);
        EXPECT_TRUE(device.commandContexts.empty());
        EXPECT_EQ(device.submitCount, 0U);
        ASSERT_EQ(device.resourceBufferStates.size(), 1U);
        EXPECT_TRUE(device.resourceBufferStates[0]->destroyed);

        processor.ShutdownLegacy();
    }

    template<typename Index>
    ResourceUploadRequestCreateInfo MakeBoxUpload(
        AssetId asset, RenderResourceHandle handle, int32 baseVertex, bool implicit = false)
    {
        // Six independently shaded quads, with disconnected UV seams at
        // geometrically identical corners. The first two vertices are unrelated.
        constexpr uint32 faces[6][4] = {
            {0, 4, 6, 2}, {1, 3, 7, 5}, {0, 1, 5, 4},
            {2, 6, 7, 3}, {0, 2, 3, 1}, {4, 5, 7, 6}};
        std::vector<Vec3> vertices{Vec3{-99.0f}, Vec3{99.0f}};
        std::vector<Index> indices;
        if (!implicit)
            indices = {0, 1, 2};
        for (const auto& face : faces)
        {
            const auto first = static_cast<int32>(vertices.size()) - baseVertex;
            for (const uint32 corner : face)
                vertices.emplace_back(corner & 1u ? 3.0f : -2.0f,
                                      corner & 2u ? 2.0f : -1.0f,
                                      corner & 4u ? 3.5f : 3.0f);
            for (int i : {0, 1, 2, 0, 2, 3})
                indices.push_back(static_cast<Index>(first + i));
        }
        auto info = MakeMeshInfo(asset, handle);
        auto& payload = std::get<MeshUploadPayload>(info.payload);
        payload.createInfo.vertexCount = vertices.size();
        payload.createInfo.indexCount = indices.size();
        payload.createInfo.indexType = sizeof(Index) == 1 ? MeshUploadIndexType::UInt8 :
            sizeof(Index) == 2 ? MeshUploadIndexType::UInt16 : MeshUploadIndexType::UInt32;
        payload.positionRange = {0, vertices.size() * sizeof(Vec3), sizeof(Vec3)};
        payload.indexRange = {payload.positionRange.size, indices.size() * sizeof(Index), sizeof(Index)};
        payload.bytes.resize(payload.positionRange.size + payload.indexRange.size);
        std::memcpy(payload.bytes.data(), vertices.data(), payload.positionRange.size);
        std::memcpy(payload.bytes.data() + payload.indexRange.offset, indices.data(), payload.indexRange.size);
        if (!implicit)
            payload.submeshes = {{0, 3, 0}, {3, 36, baseVertex}};
        info.declaredPayloadBytes = payload.bytes.size() + payload.submeshes.size() * sizeof(MeshUploadSubmesh);
        return info;
    }

    TEST_F(RenderResourceRuntimeFixture, SolidBoxUsesOnlyTheReferencedSubmeshAndExactIndexWidth)
    {
        const auto check = [&](AssetId asset, auto index, int32 base, bool implicit)
        {
            SCOPED_TRACE(asset.value);
            const auto handle = Reserve(asset, RenderResourceKind::Mesh);
            const auto owner = CreateAndQueue(MakeBoxUpload<decltype(index)>(asset, handle, base, implicit));
            ASSERT_TRUE(owner);
            ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
            EXPECT_EQ(registry.ResolveMesh(handle), nullptr);
            CompleteAndPoll();
            const auto* mesh = registry.ResolveMesh(handle);
            ASSERT_TRUE(mesh);
            EXPECT_EQ(mesh->uploadedPositionBounds.GetMin(), Vec3(-99.0f));
            EXPECT_EQ(mesh->uploadedPositionBounds.GetMax(), Vec3(99.0f));
            const auto* box = mesh->FindSolidBox(implicit ? 0u : 1u);
            ASSERT_TRUE(box);
            EXPECT_EQ(box->GetMin(), Vec3(-2.0f, -1.0f, 3.0f));
            EXPECT_EQ(box->GetMax(), Vec3(3.0f, 2.0f, 3.5f));
            EXPECT_EQ(mesh->FindSolidBox(implicit ? 1u : 0u), nullptr);
            EXPECT_EQ(mesh->FindSolidBox(std::numeric_limits<uint32>::max()), nullptr);
        };
        check(AssetId{801}, uint8{}, 2, false);
        check(AssetId{802}, uint16{}, -3, false);
        check(AssetId{803}, uint32{}, 2, false);
        check(AssetId{804}, uint32{}, 0, true);
    }

    TEST_F(RenderResourceRuntimeFixture, SolidBoxRejectsIncompleteDuplicatedOrDeformingSurfaces)
    {
        enum class Fault { Missing, Duplicate, Overlap, Reversed, Degenerate, CrossFace, Interior,
                           Nonfinite, Flat, BadIndex, NegativeBase, Wind, Skin, Strip };
        uint64 id = 810;
        for (auto fault : {Fault::Missing, Fault::Duplicate, Fault::Overlap, Fault::Reversed,
                           Fault::Degenerate, Fault::CrossFace, Fault::Interior, Fault::Nonfinite,
                           Fault::Flat, Fault::BadIndex, Fault::NegativeBase, Fault::Wind,
                           Fault::Skin, Fault::Strip})
        {
            SCOPED_TRACE(static_cast<int>(fault));
            const AssetId asset{id++};
            const auto handle = Reserve(asset, RenderResourceKind::Mesh);
            auto info = MakeBoxUpload<uint32>(asset, handle, 0);
            auto& payload = std::get<MeshUploadPayload>(info.payload);
            const auto setIndex = [&](uint32 offset, uint32 value)
            {
                std::memcpy(payload.bytes.data() + payload.indexRange.offset +
                            (3 + offset) * sizeof(uint32), &value, sizeof(value));
            };
            const auto setZ = [&](uint32 vertex, float32 z)
            {
                std::memcpy(payload.bytes.data() + vertex * sizeof(Vec3) + 2 * sizeof(float32), &z, sizeof(z));
            };
            switch (fault)
            {
            case Fault::Missing: payload.submeshes[1].indexCount = 33; break;
            case Fault::Duplicate: setIndex(4, 3); setIndex(5, 4); break;
            case Fault::Overlap: setIndex(3, 3); break; // Same face, wrong diagonal.
            case Fault::Reversed: setIndex(1, 4); setIndex(2, 3); break;
            case Fault::Degenerate: setIndex(1, 2); break;
            case Fault::CrossFace: setIndex(0, 6); break;
            case Fault::Interior: setZ(2, 3.125f); break;
            case Fault::Nonfinite: setZ(2, std::numeric_limits<float32>::quiet_NaN()); break;
            case Fault::Flat:
                for (uint32 vertex = 2; vertex < payload.createInfo.vertexCount; ++vertex)
                    setZ(vertex, 3.0f);
                break;
            case Fault::BadIndex: setIndex(35, 26); break;
            case Fault::NegativeBase: payload.submeshes[1].baseVertex = -3; break;
            case Fault::Wind:
            {
                const auto offset = payload.bytes.size();
                const Vec2 wind{-32768.0f, 1.0f};
                payload.uv1Range = {offset, payload.createInfo.vertexCount * sizeof(Vec2), sizeof(Vec2)};
                payload.bytes.resize(offset + payload.uv1Range.size);
                std::memcpy(payload.bytes.data() + offset + 2 * sizeof(Vec2), &wind, sizeof(wind));
                break;
            }
            case Fault::Skin:
            {
                const auto offset = payload.bytes.size();
                const auto bytes = payload.createInfo.vertexCount * sizeof(Vec4);
                payload.boneIndexRange = {offset, bytes, sizeof(Vec4)};
                payload.boneWeightRange = {offset + bytes, bytes, sizeof(Vec4)};
                payload.bytes.resize(offset + 2 * bytes);
                break;
            }
            case Fault::Strip: payload.submeshes[1].topology = MeshUploadPrimitiveTopology::TriangleStrip; break;
            }
            info.declaredPayloadBytes = payload.bytes.size() + payload.submeshes.size() * sizeof(MeshUploadSubmesh);
            const auto owner = CreateAndQueue(std::move(info));
            ASSERT_TRUE(owner);
            ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
            CompleteAndPoll();
            const auto* mesh = registry.ResolveMesh(handle);
            ASSERT_TRUE(mesh);
            EXPECT_EQ(mesh->FindSolidBox(1), nullptr);
        }
    }

    TEST_F(RenderResourceRuntimeFixture, SolidBoxCannotBeClaimedByBoundsOrMalformedStreams)
    {
        using State = RenderResourcePublicState;
        using Writer = RenderStatusWriter;
        for (uint64 fault = 0; fault < 4; ++fault)
        {
            SCOPED_TRACE(fault);
            const AssetId asset{860 + fault};
            const auto handle = Reserve(asset, RenderResourceKind::Mesh);
            const auto transition = [&](State before, State after, Writer writer)
            {
                return gateway->GetStatusTable().CompareExchange(
                    handle, {handle.generation, before}, {handle.generation, after}, writer);
            };
            ASSERT_TRUE(transition(State::Reserved, State::UploadQueued, Writer::Update));
            ASSERT_TRUE(transition(State::UploadQueued, State::Uploading, Writer::Render));
            ASSERT_TRUE(registry.BeginPending(handle, RenderResourceKind::Mesh, {}, asset));
            auto info = MakeBoxUpload<uint32>(asset, handle, 0);
            auto& payload = std::get<MeshUploadPayload>(info.payload);
            payload.createInfo.boundsMin = Vec3(-2.0f, -1.0f, 3.0f);
            payload.createInfo.boundsMax = Vec3(3.0f, 2.0f, 3.5f);
            ASSERT_TRUE(registry.SetPendingMeshMetadata(handle, payload));
            if (fault == 0)
            {
                ASSERT_TRUE(registry.SetPendingMeshMetadata(handle, payload.createInfo, payload.submeshes));
            }
            else
            {
                if (fault == 1)
                    payload.indexRange.offset = std::numeric_limits<uint64>::max();
                else if (fault == 2)
                    payload.positionRange.stride = sizeof(Vec4);
                else
                    payload.submeshes[1].indexOffset = std::numeric_limits<uint32>::max();
                ASSERT_TRUE(registry.SetPendingMeshMetadata(handle, payload));
            }
            ASSERT_TRUE(registry.Commit(handle));
            ASSERT_TRUE(transition(State::Uploading, State::GPUReady, Writer::Render));
            const auto* mesh = registry.ResolveMesh(handle);
            ASSERT_TRUE(mesh);
            EXPECT_EQ(mesh->FindSolidBox(1), nullptr);
        }
    }

    TEST_F(RenderResourceRuntimeFixture, SolidBoxProofFollowsCommitRollbackAndHandleGeneration)
    {
        const AssetId asset{840};
        const auto handle = Reserve(asset, RenderResourceKind::Mesh);
        const auto initial = CreateAndQueue(MakeBoxUpload<uint32>(asset, handle, 0));
        ASSERT_TRUE(initial);
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        ASSERT_TRUE(registry.ResolveMesh(handle));
        ASSERT_TRUE(registry.ResolveMesh(handle)->FindSolidBox(1));
        const auto revision = registry.GetContentRevision(handle);
        const auto replace = [&](uint64 next)
        {
            auto info = MakeBoxUpload<uint32>(asset, handle, 0);
            info.sequence += next;
            info.operation = RenderResourceContentOperation::Replace;
            info.sourceRevision = next;
            std::get<MeshUploadPayload>(info.payload).submeshes[1].indexCount = 33;
            return CreateAndQueue(std::move(info));
        };
        const auto failed = replace(1);
        ASSERT_TRUE(failed);
        device.failNextStagingCommit = true;
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::ResourceCreationFailed);
        ASSERT_TRUE(registry.ResolveMesh(handle));
        EXPECT_TRUE(registry.ResolveMesh(handle)->FindSolidBox(1));
        EXPECT_EQ(registry.GetContentRevision(handle), revision);
        const auto retry = replace(2);
        ASSERT_TRUE(retry);
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        ASSERT_TRUE(registry.ResolveMesh(handle));
        EXPECT_TRUE(registry.ResolveMesh(handle)->FindSolidBox(1));
        CompleteAndPoll();
        ASSERT_TRUE(registry.ResolveMesh(handle));
        EXPECT_FALSE(registry.ResolveMesh(handle)->FindSolidBox(1));
        EXPECT_GT(registry.GetContentRevision(handle), revision);
        ASSERT_EQ(gateway->RequestRelease(handle).code, RenderReleaseCode::Accepted);
        processor.ProcessRelease(gateway->TryDequeueRelease());
        static_cast<void>(retirement.Poll());
        const AssetId another{850};
        const auto fresh = Reserve(another, RenderResourceKind::Mesh);
        ASSERT_EQ(fresh.slot, handle.slot);
        EXPECT_NE(fresh.generation, handle.generation);
        const auto newOwner = CreateAndQueue(MakeBoxUpload<uint32>(another, fresh, 0));
        ASSERT_TRUE(newOwner);
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        EXPECT_FALSE(registry.ResolveMesh(handle));
        ASSERT_TRUE(registry.ResolveMesh(fresh));
        EXPECT_TRUE(registry.ResolveMesh(fresh)->FindSolidBox(1));
    }

    TEST_F(RenderResourceRuntimeFixture, MeshCopyIsPendingThenCommitsExactly)
    {
        const AssetId asset{1};
        const RenderResourceHandle handle = Reserve(asset, RenderResourceKind::Mesh);
        ResourceUploadRequestRef owner =
            CreateAndQueue(MakeMeshInfo(asset, handle, true));

        EXPECT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        EXPECT_EQ(gateway->QueryResourceStatus(handle).state,
                  RenderResourcePublicState::Uploading);
        EXPECT_EQ(registry.ResolveMesh(handle), nullptr);
        EXPECT_EQ(processor.PollCompletion(), GPUCompletionStatus::Pending);

        CompleteAndPoll();
        const RenderResourceStatus completedStatus =
            gateway->QueryResourceStatus(handle);
        EXPECT_EQ(completedStatus.state,
                  RenderResourcePublicState::GPUReady);
        EXPECT_EQ(completedStatus.replacementState,
                  RenderResourceReplacementState::None);
        const RenderMeshResourceData* mesh = registry.ResolveMesh(handle);
        ASSERT_NE(mesh, nullptr);
        EXPECT_EQ(mesh->buffers.size(), 2U);
        EXPECT_EQ(processor.GetInFlightCount(), 0U);
    }

    TEST_F(RenderResourceRuntimeFixture,
           StagingCommitFailureDoesNotRecordCopyOrPublishCreate)
    {
        const AssetId asset{501};
        const RenderResourceHandle handle =
            Reserve(asset, RenderResourceKind::Mesh);
        ResourceUploadRequestRef owner =
            CreateAndQueue(MakeMeshInfo(asset, handle));
        device.failNextStagingCommit = true;

        EXPECT_EQ(DequeueAndProcess(),
                  RenderUploadProcessCode::ResourceCreationFailed);

        const RenderResourceStatus status = gateway->QueryResourceStatus(handle);
        EXPECT_EQ(status.state, RenderResourcePublicState::Failed);
        EXPECT_EQ(status.failure,
                  RenderResourceFailureCode::ResourceCreationFailed);
        EXPECT_EQ(status.committedContentRevision, 0U);
        EXPECT_FALSE(registry.HasPending(handle));
        EXPECT_FALSE(registry.HasExactEntry(handle));
        EXPECT_EQ(processor.GetInFlightCount(), 0U);
        EXPECT_EQ(device.submitCount, 0U);
        ASSERT_NE(device.lastStaging, nullptr);
        EXPECT_EQ(device.lastStaging->GetCommitCount(), 1U);
        EXPECT_EQ(device.lastStaging->GetUnmapCount(), 0U);
        ASSERT_EQ(device.commandContexts.size(), 1U);
        const auto* context =
            static_cast<const FakeCommandContext*>(device.commandContexts[0].Get());
        EXPECT_EQ(context->copyBufferCount, 0U);
        EXPECT_EQ(context->copyTextureCount, 0U);
        ASSERT_EQ(device.resourceBufferStates.size(), 1U);
        EXPECT_TRUE(device.resourceBufferStates[0]->destroyed);
    }

    TEST_F(RenderResourceRuntimeFixture,
           LaterStagingCommitFailureRetiresTheEntirePendingMeshGeneration)
    {
        const AssetId asset{502};
        const RenderResourceHandle handle =
            Reserve(asset, RenderResourceKind::Mesh);
        ResourceUploadRequestRef owner =
            CreateAndQueue(MakeMeshInfo(asset, handle, true));
        device.failStagingCommitAtCreation = 2;

        EXPECT_EQ(DequeueAndProcess(),
                  RenderUploadProcessCode::ResourceCreationFailed);

        const RenderResourceStatus status = gateway->QueryResourceStatus(handle);
        EXPECT_EQ(status.state, RenderResourcePublicState::Failed);
        EXPECT_EQ(status.committedContentRevision, 0U);
        EXPECT_FALSE(registry.HasPending(handle));
        EXPECT_FALSE(registry.HasExactEntry(handle));
        EXPECT_EQ(processor.GetInFlightCount(), 0U);
        EXPECT_EQ(device.submitCount, 0U);
        ASSERT_EQ(device.commandContexts.size(), 1U);
        const auto* context =
            static_cast<const FakeCommandContext*>(device.commandContexts[0].Get());
        EXPECT_EQ(context->copyBufferCount, 1U);
        ASSERT_EQ(device.resourceBufferStates.size(), 2U);
        EXPECT_TRUE(device.resourceBufferStates[0]->destroyed);
        EXPECT_TRUE(device.resourceBufferStates[1]->destroyed);
    }

    TEST_F(RenderResourceRuntimeFixture,
           MeshTangentProvenanceControlsNormalMapTangentBasis)
    {
        const auto makeInfo = [](AssetId asset,
                                 RenderResourceHandle handle,
                                 bool hasTangentBasis)
        {
            MeshUploadPayload payload;
            payload.createInfo.vertexCount = 3;
            payload.createInfo.boundsMin = Vec3(-1.0f);
            payload.createInfo.boundsMax = Vec3(1.0f);
            payload.createInfo.hasTangentBasis = hasTangentBasis;
            payload.bytes.resize(144U, 7U);
            payload.positionRange = UploadByteRange{0, 36, 12};
            payload.normalRange = UploadByteRange{36, 36, 12};
            payload.uvRange = UploadByteRange{72, 24, 8};
            payload.tangentRange = UploadByteRange{96, 48, 16};

            ResourceUploadRequestCreateInfo info;
            info.sequence = asset.value;
            info.assetId = asset;
            info.handle = handle;
            info.kind = RenderResourceKind::Mesh;
            info.payload = std::move(payload);
            info.declaredPayloadBytes = 144;
            return info;
        };

        const RenderResourceHandle fallbackHandle =
            Reserve(AssetId{401}, RenderResourceKind::Mesh);
        ResourceUploadRequestRef fallbackOwner = CreateAndQueue(
            makeInfo(AssetId{401}, fallbackHandle, false));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();

        const MeshGPUBuffers fallback =
            registry.ResolveMeshBuffers(fallbackHandle);
        EXPECT_NE(fallback.tangentBuffer, nullptr);
        EXPECT_FALSE(fallback.hasTangents);
        EXPECT_FALSE(fallback.HasNormalMapTangentBasis());

        const RenderResourceHandle authoredHandle =
            Reserve(AssetId{402}, RenderResourceKind::Mesh);
        ResourceUploadRequestRef authoredOwner = CreateAndQueue(
            makeInfo(AssetId{402}, authoredHandle, true));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();

        const MeshGPUBuffers authored =
            registry.ResolveMeshBuffers(authoredHandle);
        EXPECT_NE(authored.tangentBuffer, nullptr);
        EXPECT_TRUE(authored.hasTangents);
        EXPECT_TRUE(authored.HasNormalMapTangentBasis());
    }

    TEST_F(RenderResourceRuntimeFixture,
           MeshUV1AvailabilityIsExactAndMissingUV1FailsClosed)
    {
        const auto makeInfo = [](AssetId asset,
                                 RenderResourceHandle handle,
                                 bool includeUV1)
        {
            MeshUploadPayload payload;
            payload.createInfo.vertexCount = 3;
            payload.createInfo.boundsMin = Vec3(-1.0f);
            payload.createInfo.boundsMax = Vec3(1.0f);
            payload.bytes.resize(includeUV1 ? 84U : 60U, 7U);
            payload.positionRange = UploadByteRange{0, 36, 12};
            payload.uvRange = UploadByteRange{36, 24, 8};
            if (includeUV1)
            {
                payload.uv1Range = UploadByteRange{60, 24, 8};
            }

            ResourceUploadRequestCreateInfo info;
            info.sequence = asset.value;
            info.assetId = asset;
            info.handle = handle;
            info.kind = RenderResourceKind::Mesh;
            info.payload = std::move(payload);
            info.declaredPayloadBytes = includeUV1 ? 84U : 60U;
            return info;
        };

        const RenderResourceHandle missingUV1Handle =
            Reserve(AssetId{403}, RenderResourceKind::Mesh);
        ResourceUploadRequestRef missingUV1Owner = CreateAndQueue(
            makeInfo(AssetId{403}, missingUV1Handle, false));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();

        const MeshGPUBuffers missingUV1 =
            registry.ResolveMeshBuffers(missingUV1Handle);
        EXPECT_TRUE(missingUV1.HasTextureCoordinateSet(0));
        EXPECT_FALSE(missingUV1.HasTextureCoordinateSet(1));
        EXPECT_FALSE(missingUV1.HasTextureCoordinateSet(2));

        const RenderResourceHandle authoredUV1Handle =
            Reserve(AssetId{404}, RenderResourceKind::Mesh);
        ResourceUploadRequestRef authoredUV1Owner = CreateAndQueue(
            makeInfo(AssetId{404}, authoredUV1Handle, true));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();

        const MeshGPUBuffers authoredUV1 =
            registry.ResolveMeshBuffers(authoredUV1Handle);
        EXPECT_TRUE(authoredUV1.HasTextureCoordinateSet(0));
        EXPECT_TRUE(authoredUV1.HasTextureCoordinateSet(1));
        EXPECT_NE(authoredUV1.uv1Buffer, nullptr);
    }

    TEST_F(RenderResourceRuntimeFixture,
           RayTracingMeshUploadsDeclareImmutableGeometryUsage)
    {
        device.capabilities.supportsRaytracing = true;
        const AssetId asset{31};
        const RenderResourceHandle handle =
            Reserve(asset, RenderResourceKind::Mesh);
        ResourceUploadRequestRef owner =
            CreateAndQueue(MakeMeshInfo(asset, handle, true));

        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        ASSERT_EQ(device.createdBufferDescs.size(), 2U);
        for (const RHIBufferDesc& desc : device.createdBufferDescs)
        {
            EXPECT_TRUE(HasFlag(
                desc.usage, RHIBufferUsage::AccelerationStructureInput));
            EXPECT_TRUE(HasFlag(desc.usage,
                                RHIBufferUsage::DeviceAddress));
            EXPECT_TRUE(HasFlag(desc.usage,
                                RHIBufferUsage::ShaderResource));
            EXPECT_TRUE(HasFlag(desc.usage, RHIBufferUsage::CopyDst));
        }

        CompleteAndPoll();
        EXPECT_NE(registry.ResolveMesh(handle), nullptr);
    }

    TEST_F(RenderResourceRuntimeFixture, TextureAndMaterialCommitWithExactDependencies)
    {
        const AssetId textureAsset{2};
        const RenderResourceHandle textureHandle =
            Reserve(textureAsset, RenderResourceKind::Texture);
        ResourceUploadRequestRef textureOwner =
            CreateAndQueue(MakeTextureInfo(textureAsset, textureHandle));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        ASSERT_NE(registry.ResolveTexture(textureHandle), nullptr);

        const AssetId materialAsset{3};
        const RenderResourceHandle materialHandle =
            Reserve(materialAsset, RenderResourceKind::Material);
        ResourceUploadRequestRef materialOwner = CreateAndQueue(
            MakeMaterialInfo(materialAsset,
                             materialHandle,
                             {textureHandle}));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();

        const RenderMaterialResourceData* material =
            registry.ResolveMaterial(materialHandle);
        ASSERT_NE(material, nullptr);
        EXPECT_NE(material->constants.Get(), nullptr);
        EXPECT_EQ(material->samplers.size(), 1U);
        const auto* dependencies = registry.GetDependencies(materialHandle);
        ASSERT_NE(dependencies, nullptr);
        ASSERT_EQ(dependencies->size(), 1U);
        EXPECT_EQ((*dependencies)[0], textureHandle);
    }

    TEST_F(RenderResourceRuntimeFixture,
           MaterialUploadEncodesTheFullSharedGPUConstantsABI)
    {
        const AssetId textureAsset{35};
        const RenderResourceHandle textureHandle =
            Reserve(textureAsset, RenderResourceKind::Texture);
        ResourceUploadRequestRef textureOwner = CreateAndQueue(
            MakeTextureInfo(textureAsset, textureHandle));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();

        const AssetId materialAsset{36};
        const RenderResourceHandle materialHandle =
            Reserve(materialAsset, RenderResourceKind::Material);
        ResourceUploadRequestCreateInfo info = MakeMaterialInfo(
            materialAsset, materialHandle, {textureHandle});
        MaterialUploadPayload& payload =
            std::get<MaterialUploadPayload>(info.payload);
        ASSERT_EQ(payload.textureBindings.size(), 1U);
        MaterialUploadTextureBinding& baseColor = payload.textureBindings.front();
        baseColor.uvSet = 1;
        baseColor.scale = {2.0f, 3.0f};
        baseColor.offset = {0.25f, -0.5f};
        baseColor.rotation = 0.5f;
        payload.sourceData.baseColorFactor = {0.1f, 0.2f, 0.3f, 0.4f};
        payload.sourceData.metallicFactor = 0.7f;
        payload.sourceData.roughnessFactor = 0.8f;

        ResourceUploadRequestRef materialOwner = CreateAndQueue(std::move(info));
        const size_t bufferCountBeforeMaterial = device.createdBufferDescs.size();
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);

        ASSERT_EQ(device.createdBufferDescs.size(), bufferCountBeforeMaterial + 1U);
        const RHIBufferDesc& constantsBuffer =
            device.createdBufferDescs[bufferCountBeforeMaterial];
        constexpr uint64 alignedMaterialConstantsSize =
            (sizeof(MaterialGPUConstants) + 255u) & ~uint64{255u};
        EXPECT_EQ(constantsBuffer.size, alignedMaterialConstantsSize);
        EXPECT_TRUE(HasFlag(constantsBuffer.usage, RHIBufferUsage::Constant));
        EXPECT_TRUE(HasFlag(constantsBuffer.usage, RHIBufferUsage::CopyDst));

        ASSERT_NE(device.lastStaging, nullptr);
        const std::vector<uint8>& staging = device.lastStaging->GetStorage();
        ASSERT_EQ(staging.size(), sizeof(MaterialGPUConstants));
        MaterialGPUConstants constants{};
        std::memcpy(&constants, staging.data(), sizeof(constants));
        EXPECT_EQ(constants.baseColorFactor,
                  (Vec4{0.1f, 0.2f, 0.3f, 0.4f}));
        EXPECT_FLOAT_EQ(constants.metallicFactor, 0.7f);
        EXPECT_FLOAT_EQ(constants.roughnessFactor, 0.8f);
        EXPECT_EQ(constants.uvTransforms[0].scaleOffset,
                  (Vec4{2.0f, 3.0f, 0.25f, -0.5f}));
        EXPECT_NEAR(constants.uvTransforms[0].rotationUVSet.x,
                    std::cos(0.5f),
                    1.0e-6f);
        EXPECT_NEAR(constants.uvTransforms[0].rotationUVSet.y,
                    std::sin(0.5f),
                    1.0e-6f);
        EXPECT_FLOAT_EQ(constants.uvTransforms[0].rotationUVSet.z, 1.0f);

        // Slots without a binding retain the identity transform and UV0.
        EXPECT_EQ(constants.uvTransforms[1].scaleOffset,
                  (Vec4{1.0f, 1.0f, 0.0f, 0.0f}));
        EXPECT_EQ(constants.uvTransforms[1].rotationUVSet,
                  (Vec4{1.0f, 0.0f, 0.0f, 0.0f}));

        const auto copyContext = std::find_if(
            device.commandContexts.rbegin(),
            device.commandContexts.rend(),
            [](const RHICommandContextRef& candidate)
            {
                const auto* context =
                    static_cast<const FakeCommandContext*>(candidate.Get());
                return !context->bufferCopies.empty();
            });
        ASSERT_NE(copyContext, device.commandContexts.rend());
        const auto* context =
            static_cast<const FakeCommandContext*>(copyContext->Get());
        ASSERT_EQ(context->bufferCopies.size(), 1U);
        EXPECT_EQ(context->bufferCopies[0].sourceOffset, 0U);
        EXPECT_EQ(context->bufferCopies[0].destinationOffset, 0U);
        EXPECT_EQ(context->bufferCopies[0].size, sizeof(MaterialGPUConstants));

        CompleteAndPoll();
        const RenderMaterialResourceData* material =
            registry.ResolveMaterial(materialHandle);
        ASSERT_NE(material, nullptr);
        ASSERT_NE(material->constants, nullptr);
        EXPECT_EQ(material->constants->GetSize(),
                  alignedMaterialConstantsSize);
    }

    TEST_F(RenderResourceRuntimeFixture,
           MaterialUploadPreservesStaticDescriptorInRegistry)
    {
        MaterialStaticDescriptor expected;
        expected.shadingModel = MaterialShadingModel::ToonLit;
        expected.programFamily =
            std::string(GetMaterialProgramFamily(expected.shadingModel));
        expected.cullMode = MaterialCullMode::NoCull;
        expected.shadowPolicy = MaterialShadowPolicy::Receive;
        expected.sortPriority = 17;

        const AssetId materialAsset{33};
        const RenderResourceHandle materialHandle =
            Reserve(materialAsset, RenderResourceKind::Material);
        ResourceUploadRequestCreateInfo info =
            MakeMaterialInfo(materialAsset, materialHandle, {}, expected);
        std::get<MaterialUploadPayload>(info.payload).sourceData.doubleSided =
            true;
        ResourceUploadRequestRef materialOwner = CreateAndQueue(std::move(info));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();

        const RenderMaterialResourceData* material =
            registry.ResolveMaterial(materialHandle);
        ASSERT_NE(material, nullptr);
        const MaterialStaticDescriptor& observed = material->staticDescriptor;
        EXPECT_EQ(observed.domain, expected.domain);
        EXPECT_EQ(observed.shadingModel, expected.shadingModel);
        EXPECT_EQ(observed.blendMode, expected.blendMode);
        EXPECT_EQ(observed.cullMode, expected.cullMode);
        EXPECT_EQ(observed.shadowPolicy, expected.shadowPolicy);
        EXPECT_EQ(observed.translucencyPhase, expected.translucencyPhase);
        EXPECT_EQ(observed.sortPriority, expected.sortPriority);
        EXPECT_EQ(observed.featureMask, expected.featureMask);
        EXPECT_EQ(observed.programFamily, expected.programFamily);
        EXPECT_EQ(observed.parameterLayoutHash, expected.parameterLayoutHash);
    }

    TEST_F(RenderResourceRuntimeFixture,
           RegistryRejectsDirectMaterialMetadataMismatch)
    {
        const AssetId materialAsset{34};
        const RenderResourceHandle materialHandle =
            Reserve(materialAsset, RenderResourceKind::Material);
        ASSERT_TRUE(gateway->GetStatusTable().CompareExchange(
            materialHandle,
            PackedRenderResourceStatus{materialHandle.generation,
                                       RenderResourcePublicState::Reserved,
                                       RenderResourceFailureCode::None},
            PackedRenderResourceStatus{materialHandle.generation,
                                       RenderResourcePublicState::UploadQueued,
                                       RenderResourceFailureCode::None},
            RenderStatusWriter::Update));
        ASSERT_TRUE(gateway->GetStatusTable().CompareExchange(
            materialHandle,
            PackedRenderResourceStatus{materialHandle.generation,
                                       RenderResourcePublicState::UploadQueued,
                                       RenderResourceFailureCode::None},
            PackedRenderResourceStatus{materialHandle.generation,
                                       RenderResourcePublicState::Uploading,
                                       RenderResourceFailureCode::None},
            RenderStatusWriter::Render));
        ASSERT_TRUE(registry.BeginPending(materialHandle,
                                          RenderResourceKind::Material,
                                          {},
                                          materialAsset));

        MaterialUploadPayload payload;
        payload.staticDescriptor.parameterLayoutHash ^= 0x1ull;
        EXPECT_FALSE(registry.SetPendingMaterialMetadata(materialHandle,
                                                         payload));

        payload = {};
        MaterialUploadTextureBinding binding;
        binding.texture = RenderResourceHandle{2, 1};
        binding.uvSet = 2;
        payload.textureBindings.push_back(binding);
        payload.sourceData.textureFlags = 1U;
        payload.staticDescriptor.featureMask = 1U;
        EXPECT_FALSE(registry.SetPendingMaterialMetadata(materialHandle,
                                                         payload));

        binding.uvSet = 0;
        payload.textureBindings.front() = binding;
        payload.sourceData.textureFlags = 0U;
        EXPECT_FALSE(registry.SetPendingMaterialMetadata(materialHandle,
                                                         payload));

        payload = {};
        payload.staticDescriptor.featureMask =
            1ull << static_cast<uint32>(MaterialTextureSlot::ToonRamp);
        EXPECT_FALSE(registry.SetPendingMaterialMetadata(materialHandle,
                                                         payload));
        EXPECT_TRUE(registry.HasPending(materialHandle));
        EXPECT_TRUE(registry.RetirePending(materialHandle));
    }

    TEST_F(RenderResourceRuntimeFixture, TextureUploadUsesSafeFootprintsAndExpandsRGB8)
    {
        const AssetId asset{16};
        const RenderResourceHandle handle =
            Reserve(asset, RenderResourceKind::Texture);
        TextureUploadPayload payload;
        payload.createInfo.width = 3;
        payload.createInfo.height = 2;
        payload.createInfo.depth = 1;
        payload.createInfo.mipLevels = 1;
        payload.createInfo.arrayLayers = 1;
        payload.createInfo.format = TextureUploadFormat::RGB8;
        payload.createInfo.isSRGB = false;
        payload.bytes = {
            1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0,
            10, 11, 12, 13, 14, 15, 16, 17, 18, 0, 0, 0};
        payload.subresources.push_back(
            TextureUploadSubresource{UploadByteRange{0, 24, 0},
                                     0,
                                     0,
                                     12,
                                     24});
        ResourceUploadRequestCreateInfo info;
        info.sequence = asset.value;
        info.assetId = asset;
        info.handle = handle;
        info.kind = RenderResourceKind::Texture;
        info.payload = std::move(payload);
        info.declaredPayloadBytes =
            24 + sizeof(TextureUploadSubresource);
        ResourceUploadRequestRef owner = CreateAndQueue(std::move(info));

        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        ASSERT_NE(device.lastStaging, nullptr);
        EXPECT_EQ(device.lastStaging->GetSize(), 512U);
        const std::vector<uint8>& staging = device.lastStaging->GetStorage();
        ASSERT_EQ(staging.size(), 512U);
        EXPECT_EQ((std::array<uint8, 12>{staging[0],
                                        staging[1],
                                        staging[2],
                                        staging[3],
                                        staging[4],
                                        staging[5],
                                        staging[6],
                                        staging[7],
                                        staging[8],
                                        staging[9],
                                        staging[10],
                                        staging[11]}),
                  (std::array<uint8, 12>{1, 2, 3, 255,
                                        4, 5, 6, 255,
                                        7, 8, 9, 255}));
        EXPECT_EQ((std::array<uint8, 4>{staging[256],
                                       staging[257],
                                       staging[258],
                                       staging[259]}),
                  (std::array<uint8, 4>{10, 11, 12, 255}));
        ASSERT_FALSE(device.commandContexts.empty());
        const auto copyContext = std::find_if(
            device.commandContexts.rbegin(),
            device.commandContexts.rend(),
            [](const RHICommandContextRef& candidate)
            {
                return candidate->GetQueueType() ==
                    RHICommandQueueType::Copy;
            });
        ASSERT_NE(copyContext, device.commandContexts.rend());
        auto* context = static_cast<FakeCommandContext*>(copyContext->Get());
        ASSERT_EQ(context->textureCopies.size(), 1U);
        EXPECT_EQ(context->textureCopies[0].bufferOffset, 0U);
        EXPECT_EQ(context->textureCopies[0].bufferRowPitch, 256U);
        EXPECT_EQ(context->textureCopies[0].bufferImageHeight, 2U);

        CompleteAndPoll();
        const RenderTextureResourceData* texture =
            registry.ResolveTexture(handle);
        ASSERT_NE(texture, nullptr);
        EXPECT_EQ(texture->texture->GetFormat(), RHIFormat::RGBA8_UNORM);
    }

    TEST_F(RenderResourceRuntimeFixture, CubemapUsesLogicalCubeCountAndPhysicalFaces)
    {
        const AssetId asset{18};
        const RenderResourceHandle handle =
            Reserve(asset, RenderResourceKind::Texture);
        TextureUploadPayload payload;
        payload.createInfo.width = 1;
        payload.createInfo.height = 1;
        payload.createInfo.depth = 1;
        payload.createInfo.mipLevels = 1;
        payload.createInfo.arrayLayers = 6;
        payload.createInfo.format = TextureUploadFormat::RGBA8;
        payload.createInfo.isCubemap = true;
        payload.bytes.resize(24U, 42U);
        for (uint32 face = 0; face < 6U; ++face)
        {
            payload.subresources.push_back(TextureUploadSubresource{
                UploadByteRange{face * 4U, 4, 0}, 0, face, 4, 4});
        }
        ResourceUploadRequestCreateInfo info;
        info.sequence = asset.value;
        info.assetId = asset;
        info.handle = handle;
        info.kind = RenderResourceKind::Texture;
        info.payload = std::move(payload);
        info.declaredPayloadBytes =
            24 + 6U * sizeof(TextureUploadSubresource);
        ResourceUploadRequestRef owner = CreateAndQueue(std::move(info));

        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        ASSERT_FALSE(device.commandContexts.empty());
        const auto copyContext = std::find_if(
            device.commandContexts.rbegin(),
            device.commandContexts.rend(),
            [](const RHICommandContextRef& candidate)
            {
                return candidate->GetQueueType() ==
                    RHICommandQueueType::Copy;
            });
        ASSERT_NE(copyContext, device.commandContexts.rend());
        auto* context = static_cast<FakeCommandContext*>(copyContext->Get());
        ASSERT_EQ(context->textureCopies.size(), 6U);
        for (uint32 face = 0; face < 6U; ++face)
        {
            EXPECT_EQ(context->textureCopies[face].textureSubresource, face);
        }

        CompleteAndPoll();
        const RenderTextureResourceData* texture =
            registry.ResolveTexture(handle);
        ASSERT_NE(texture, nullptr);
        EXPECT_EQ(texture->texture->GetDimension(),
                  RHITextureDimension::TextureCube);
        EXPECT_EQ(texture->texture->GetArraySize(), 1U);
    }

    TEST_F(RenderResourceRuntimeFixture, FactoryRejectsSchemaAndRangeBeforeRender)
    {
        const RenderResourceHandle handle = Reserve(AssetId{4}, RenderResourceKind::Mesh);
        ResourceUploadRequestCreateInfo schema = MakeMeshInfo(AssetId{4}, handle);
        schema.schemaVersion += 1;
        EXPECT_EQ(ResourceUploadRequest::Create(schema).code,
                  ResourceUploadRequestCreateCode::InvalidSchema);

        ResourceUploadRequestCreateInfo range = MakeMeshInfo(AssetId{4}, handle);
        std::get<MeshUploadPayload>(range.payload).positionRange.offset = 1000;
        EXPECT_EQ(ResourceUploadRequest::Create(range).code,
                  ResourceUploadRequestCreateCode::InvalidPayload);
    }

    TEST_F(RenderResourceRuntimeFixture, MissingExactDependencyFailsWithoutRHIWork)
    {
        const RenderResourceHandle staleTexture{77, 1};
        const AssetId asset{5};
        const RenderResourceHandle handle =
            Reserve(asset, RenderResourceKind::Material);
        ResourceUploadRequestRef owner = CreateAndQueue(
            MakeMaterialInfo(asset, handle, {staleTexture}));

        EXPECT_EQ(DequeueAndProcess(),
                  RenderUploadProcessCode::DependencyUnavailable);
        const RenderResourceStatus status = gateway->QueryResourceStatus(handle);
        EXPECT_EQ(status.state, RenderResourcePublicState::Failed);
        EXPECT_EQ(status.failure,
                  RenderResourceFailureCode::DependencyUnavailable);
        EXPECT_EQ(device.createCallCount, 0U);
    }

    TEST_F(RenderResourceRuntimeFixture, NthCreationFailureRetiresPartialObjects)
    {
        const AssetId asset{6};
        const RenderResourceHandle handle = Reserve(asset, RenderResourceKind::Mesh);
        ResourceUploadRequestRef owner =
            CreateAndQueue(MakeMeshInfo(asset, handle, true));
        device.failCreateAt = 2;

        EXPECT_EQ(DequeueAndProcess(),
                  RenderUploadProcessCode::ResourceCreationFailed);
        EXPECT_EQ(gateway->QueryResourceStatus(handle).state,
                  RenderResourcePublicState::Failed);
        ASSERT_EQ(device.resourceBufferStates.size(), 1U);
        EXPECT_TRUE(device.resourceBufferStates.front()->destroyed);
        EXPECT_FALSE(registry.HasExactEntry(handle));
    }

    TEST_F(RenderResourceRuntimeFixture, SubmissionFailureRetiresCreatedObjects)
    {
        const AssetId asset{7};
        const RenderResourceHandle handle = Reserve(asset, RenderResourceKind::Mesh);
        ResourceUploadRequestRef owner =
            CreateAndQueue(MakeMeshInfo(asset, handle));
        device.failSubmit = true;

        EXPECT_EQ(DequeueAndProcess(), RenderUploadProcessCode::SubmissionFailed);
        const RenderResourceStatus status = gateway->QueryResourceStatus(handle);
        EXPECT_EQ(status.state, RenderResourcePublicState::Failed);
        EXPECT_EQ(status.failure,
                  RenderResourceFailureCode::UploadSubmissionFailed);
        ASSERT_EQ(device.resourceBufferStates.size(), 1U);
        EXPECT_TRUE(device.resourceBufferStates.front()->destroyed);
    }

    TEST_F(RenderResourceRuntimeFixture, ReleaseCoversReservedQueuedAndFailed)
    {
        const RenderResourceHandle reserved =
            Reserve(AssetId{8}, RenderResourceKind::Mesh);
        EXPECT_EQ(gateway->RequestRelease(reserved).code,
                  RenderReleaseCode::Accepted);
        processor.ProcessRelease(gateway->TryDequeueRelease());
        EXPECT_EQ(gateway->QueryResourceStatus(reserved).state,
                  RenderResourcePublicState::Released);

        const AssetId queuedAsset{9};
        const RenderResourceHandle queued =
            Reserve(queuedAsset, RenderResourceKind::Mesh);
        ResourceUploadRequestRef queuedOwner =
            CreateAndQueue(MakeMeshInfo(queuedAsset, queued));
        EXPECT_EQ(gateway->RequestRelease(queued).code,
                  RenderReleaseCode::Accepted);
        processor.ProcessRelease(gateway->TryDequeueRelease());
        EXPECT_EQ(gateway->QueryResourceStatus(queued).state,
                  RenderResourcePublicState::Released);
        EXPECT_EQ(DequeueAndProcess(), RenderUploadProcessCode::StaleState);

        const AssetId failedAsset{10};
        const RenderResourceHandle failed =
            Reserve(failedAsset, RenderResourceKind::Mesh);
        ResourceUploadRequestRef failedOwner =
            CreateAndQueue(MakeMeshInfo(failedAsset, failed));
        device.failContextCreation = true;
        EXPECT_EQ(DequeueAndProcess(),
                  RenderUploadProcessCode::ResourceCreationFailed);
        device.failContextCreation = false;
        EXPECT_EQ(gateway->RequestRelease(failed).code,
                  RenderReleaseCode::Accepted);
        processor.ProcessRelease(gateway->TryDequeueRelease());
        EXPECT_EQ(gateway->QueryResourceStatus(failed).state,
                  RenderResourcePublicState::Released);
    }

    TEST_F(RenderResourceRuntimeFixture, ReleaseWhileUploadingNeverPublishesReady)
    {
        const AssetId asset{11};
        const RenderResourceHandle handle = Reserve(asset, RenderResourceKind::Mesh);
        ResourceUploadRequestRef owner =
            CreateAndQueue(MakeMeshInfo(asset, handle));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        EXPECT_EQ(gateway->RequestRelease(handle).code,
                  RenderReleaseCode::Accepted);
        processor.ProcessRelease(gateway->TryDequeueRelease());

        CompleteAndPoll();
        EXPECT_EQ(gateway->QueryResourceStatus(handle).state,
                  RenderResourcePublicState::Released);
        EXPECT_EQ(registry.ResolveMesh(handle), nullptr);
    }

    TEST_F(RenderResourceRuntimeFixture, ReadyReleaseRetiresUntilRecordedTokenCompletes)
    {
        const AssetId asset{12};
        const RenderResourceHandle handle = Reserve(asset, RenderResourceKind::Mesh);
        ResourceUploadRequestRef owner =
            CreateAndQueue(MakeMeshInfo(asset, handle));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        ASSERT_EQ(device.resourceBufferStates.size(), 1U);
        const auto destruction = device.resourceBufferStates.front();

        EXPECT_EQ(gateway->RequestRelease(handle).code,
                  RenderReleaseCode::Accepted);
        processor.ProcessRelease(gateway->TryDequeueRelease());
        EXPECT_EQ(gateway->QueryResourceStatus(handle).state,
                  RenderResourcePublicState::Released);
        EXPECT_FALSE(destruction->destroyed);
        EXPECT_EQ(retirement.GetDiagnostics().entryCount, 1U);
        EXPECT_EQ(retirement.Poll(), GPUCompletionStatus::Completed);
        EXPECT_TRUE(destruction->destroyed);
    }

    TEST_F(RenderResourceRuntimeFixture, StaleGenerationCannotResolveReplacement)
    {
        const AssetId firstAsset{13};
        const RenderResourceHandle first =
            Reserve(firstAsset, RenderResourceKind::Texture);
        ResourceUploadRequestRef firstOwner =
            CreateAndQueue(MakeTextureInfo(firstAsset, first));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        ASSERT_NE(registry.ResolveTexture(first), nullptr);
        const RenderResourceStatus firstReady =
            gateway->QueryResourceStatus(first);
        EXPECT_EQ(firstReady.state, RenderResourcePublicState::GPUReady);
        EXPECT_EQ(firstReady.committedContentRevision,
                  registry.GetContentRevision(first));
        EXPECT_NE(firstReady.committedContentRevision, 0U);
        ASSERT_EQ(gateway->RequestRelease(first).code,
                  RenderReleaseCode::Accepted);
        processor.ProcessRelease(gateway->TryDequeueRelease());
        const RenderResourceStatus released = gateway->QueryResourceStatus(first);
        EXPECT_EQ(released.state, RenderResourcePublicState::Released);
        EXPECT_EQ(released.committedContentRevision, 0U);
        static_cast<void>(retirement.Poll());

        const AssetId secondAsset{14};
        const RenderResourceHandle second =
            Reserve(secondAsset, RenderResourceKind::Texture);
        EXPECT_EQ(second.slot, first.slot);
        EXPECT_EQ(second.generation, first.generation + 1U);
        const RenderResourceStatus secondReserved =
            gateway->QueryResourceStatus(second);
        EXPECT_EQ(secondReserved.state, RenderResourcePublicState::Reserved);
        EXPECT_EQ(secondReserved.committedContentRevision, 0U);
        ResourceUploadRequestRef secondOwner =
            CreateAndQueue(MakeTextureInfo(secondAsset, second));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();

        const RenderResourceStatus secondReady =
            gateway->QueryResourceStatus(second);
        EXPECT_EQ(secondReady.committedContentRevision,
                  registry.GetContentRevision(second));
        EXPECT_NE(secondReady.committedContentRevision, 0U);

        EXPECT_EQ(registry.ResolveTexture(first), nullptr);
        EXPECT_NE(registry.ResolveTexture(second), nullptr);
    }

    TEST_F(RenderResourceRuntimeFixture,
           ContentReplacementKeepsCommittedTextureUsableUntilCompletion)
    {
        const AssetId asset{141};
        const RenderResourceHandle handle =
            Reserve(asset, RenderResourceKind::Texture);
        ResourceUploadRequestRef initialOwner =
            CreateAndQueue(MakeTextureInfo(asset, handle));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();

        const RenderTextureResourceData* const initial =
            registry.ResolveTexture(handle);
        ASSERT_NE(initial, nullptr);
        RHITexture* const initialTexture = initial->texture.Get();
        const uint64 initialContentRevision =
            registry.GetContentRevision(handle);
        const RenderResourceStatus initialStatus =
            gateway->QueryResourceStatus(handle);
        EXPECT_EQ(initialStatus.committedContentRevision,
                  initialContentRevision);
        EXPECT_NE(initialStatus.committedContentRevision, 0U);

        ResourceUploadRequestCreateInfo replacement =
            MakeTextureInfo(asset, handle);
        replacement.sequence = 142;
        replacement.operation = RenderResourceContentOperation::Replace;
        replacement.sourceRevision = 1;
        ResourceUploadRequestRef replacementOwner =
            CreateAndQueue(std::move(replacement));

        const RenderResourceStatus queuedStatus =
            gateway->QueryResourceStatus(handle);
        EXPECT_EQ(queuedStatus.state, RenderResourcePublicState::GPUReady);
        EXPECT_EQ(queuedStatus.replacementState,
                  RenderResourceReplacementState::Queued);
        EXPECT_EQ(queuedStatus.pendingSourceRevision, 1U);
        EXPECT_EQ(queuedStatus.committedContentRevision,
                  initialContentRevision);
        EXPECT_TRUE(registry.IsGPUReadyExact(handle));
        ASSERT_NE(registry.ResolveTexture(handle), nullptr);
        EXPECT_EQ(registry.ResolveTexture(handle)->texture.Get(), initialTexture);

        const RenderResourceReserveResult existing =
            gateway->ReserveResource(asset, RenderResourceKind::Texture);
        EXPECT_EQ(existing.code, RenderResourceReserveCode::Existing);
        EXPECT_EQ(existing.status.state, RenderResourcePublicState::GPUReady);
        EXPECT_EQ(existing.status.replacementState,
                  RenderResourceReplacementState::Queued);
        EXPECT_EQ(existing.status.pendingSourceRevision, 1U);

        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        const RenderResourceStatus uploadingStatus =
            gateway->QueryResourceStatus(handle);
        EXPECT_EQ(uploadingStatus.state,
                  RenderResourcePublicState::GPUReady);
        EXPECT_EQ(uploadingStatus.replacementState,
                  RenderResourceReplacementState::Uploading);
        EXPECT_EQ(uploadingStatus.pendingSourceRevision, 1U);
        EXPECT_EQ(uploadingStatus.committedContentRevision,
                  initialContentRevision);
        EXPECT_TRUE(registry.IsGPUReadyExact(handle));
        ASSERT_NE(registry.ResolveTexture(handle), nullptr);
        EXPECT_EQ(registry.ResolveTexture(handle)->texture.Get(), initialTexture);

        CompleteAndPoll();
        const RenderResourceStatus completedStatus =
            gateway->QueryResourceStatus(handle);
        EXPECT_EQ(completedStatus.state,
                  RenderResourcePublicState::GPUReady);
        EXPECT_EQ(completedStatus.replacementState,
                  RenderResourceReplacementState::None);
        EXPECT_EQ(completedStatus.pendingSourceRevision, 0U);
        ASSERT_NE(registry.ResolveTexture(handle), nullptr);
        EXPECT_NE(registry.ResolveTexture(handle)->texture.Get(), initialTexture);
        EXPECT_GT(registry.GetContentRevision(handle), initialContentRevision);
        EXPECT_EQ(completedStatus.committedContentRevision,
                  registry.GetContentRevision(handle));
        EXPECT_EQ(registry.GetCommittedSourceRevision(handle), 1U);
        EXPECT_EQ(registry.GetPendingSourceRevision(handle), 0U);
        EXPECT_EQ(retirement.GetDiagnostics().entryCount, 1U);
    }

    TEST_F(RenderResourceRuntimeFixture,
           StagingCommitFailurePreservesCommittedReplacementContent)
    {
        const AssetId asset{503};
        const RenderResourceHandle handle =
            Reserve(asset, RenderResourceKind::Texture);
        ResourceUploadRequestRef initialOwner =
            CreateAndQueue(MakeTextureInfo(asset, handle));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();

        const RenderTextureResourceData* const initial =
            registry.ResolveTexture(handle);
        ASSERT_NE(initial, nullptr);
        RHITexture* const initialTexture = initial->texture.Get();
        const uint64 initialContentRevision =
            registry.GetContentRevision(handle);
        EXPECT_EQ(retirement.GetDiagnostics().entryCount, 0U);

        ResourceUploadRequestCreateInfo replacement =
            MakeTextureInfo(asset, handle);
        replacement.sequence = 504;
        replacement.operation = RenderResourceContentOperation::Replace;
        replacement.sourceRevision = 1;
        ResourceUploadRequestRef replacementOwner =
            CreateAndQueue(std::move(replacement));
        device.failNextStagingCommit = true;

        EXPECT_EQ(DequeueAndProcess(),
                  RenderUploadProcessCode::ResourceCreationFailed);

        const RenderResourceStatus status = gateway->QueryResourceStatus(handle);
        EXPECT_EQ(status.state, RenderResourcePublicState::GPUReady);
        EXPECT_EQ(status.failure,
                  RenderResourceFailureCode::ResourceCreationFailed);
        EXPECT_EQ(status.replacementState,
                  RenderResourceReplacementState::None);
        EXPECT_EQ(status.pendingSourceRevision, 0U);
        EXPECT_EQ(status.committedContentRevision, initialContentRevision);
        EXPECT_TRUE(registry.IsGPUReadyExact(handle));
        ASSERT_NE(registry.ResolveTexture(handle), nullptr);
        EXPECT_EQ(registry.ResolveTexture(handle)->texture.Get(), initialTexture);
        EXPECT_EQ(registry.GetContentRevision(handle), initialContentRevision);
        EXPECT_EQ(processor.GetInFlightCount(), 0U);
        EXPECT_EQ(device.submitCount, 1U);
        ASSERT_NE(device.lastStaging, nullptr);
        EXPECT_EQ(device.lastStaging->GetCommitCount(), 1U);
        EXPECT_EQ(device.lastStaging->GetUnmapCount(), 0U);
    }

    TEST_F(RenderResourceRuntimeFixture,
           MaterialReplacementPublishesDescriptorAndFailedReplacePreservesIt)
    {
        const AssetId asset{504};
        const RenderResourceHandle handle =
            Reserve(asset, RenderResourceKind::Material);
        ResourceUploadRequestRef initialOwner =
            CreateAndQueue(MakeMaterialInfo(asset, handle, {}));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();

        const RenderMaterialResourceData* const initial =
            registry.ResolveMaterial(handle);
        ASSERT_NE(initial, nullptr);
        const std::string initialProgramFamily =
            initial->staticDescriptor.programFamily;
        const uint64 initialContentRevision =
            registry.GetContentRevision(handle);

        MaterialStaticDescriptor unlitDescriptor;
        unlitDescriptor.shadingModel = MaterialShadingModel::Unlit;
        unlitDescriptor.programFamily = std::string(
            GetMaterialProgramFamily(unlitDescriptor.shadingModel));
        unlitDescriptor.sortPriority = 17;
        ResourceUploadRequestCreateInfo replacement =
            MakeMaterialInfo(asset, handle, {}, unlitDescriptor);
        std::get<MaterialUploadPayload>(replacement.payload)
            .sourceData.workflow = MaterialSourceWorkflow::Unlit;
        replacement.sequence = 505;
        replacement.operation = RenderResourceContentOperation::Replace;
        replacement.sourceRevision = 1;
        ResourceUploadRequestRef replacementOwner =
            CreateAndQueue(std::move(replacement));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();

        const RenderMaterialResourceData* const replaced =
            registry.ResolveMaterial(handle);
        ASSERT_NE(replaced, nullptr);
        EXPECT_EQ(replaced->staticDescriptor.shadingModel,
                  MaterialShadingModel::Unlit);
        EXPECT_EQ(replaced->staticDescriptor.programFamily,
                  GetMaterialProgramFamily(MaterialShadingModel::Unlit));
        EXPECT_NE(replaced->staticDescriptor.programFamily,
                  initialProgramFamily);
        EXPECT_EQ(replaced->staticDescriptor.sortPriority, 17);
        const uint64 replacedContentRevision =
            registry.GetContentRevision(handle);
        EXPECT_GT(replacedContentRevision, initialContentRevision);
        EXPECT_EQ(registry.GetCommittedSourceRevision(handle), 1U);

        MaterialStaticDescriptor failedDescriptor;
        failedDescriptor.shadingModel = MaterialShadingModel::ToonLit;
        failedDescriptor.programFamily = std::string(
            GetMaterialProgramFamily(failedDescriptor.shadingModel));
        failedDescriptor.sortPriority = 99;
        ResourceUploadRequestCreateInfo failedReplacement =
            MakeMaterialInfo(asset, handle, {}, failedDescriptor);
        failedReplacement.sequence = 506;
        failedReplacement.operation = RenderResourceContentOperation::Replace;
        failedReplacement.sourceRevision = 2;
        ResourceUploadRequestRef failedOwner =
            CreateAndQueue(std::move(failedReplacement));
        device.failNextStagingCommit = true;

        EXPECT_EQ(DequeueAndProcess(),
                  RenderUploadProcessCode::ResourceCreationFailed);
        EXPECT_FALSE(registry.HasPending(handle));
        const RenderMaterialResourceData* const preserved =
            registry.ResolveMaterial(handle);
        ASSERT_NE(preserved, nullptr);
        EXPECT_EQ(preserved->staticDescriptor.shadingModel,
                  MaterialShadingModel::Unlit);
        EXPECT_EQ(preserved->staticDescriptor.programFamily,
                  GetMaterialProgramFamily(MaterialShadingModel::Unlit));
        EXPECT_EQ(preserved->staticDescriptor.sortPriority, 17);
        EXPECT_EQ(registry.GetContentRevision(handle), replacedContentRevision);
        EXPECT_EQ(registry.GetCommittedSourceRevision(handle), 1U);
        EXPECT_EQ(registry.GetPendingSourceRevision(handle), 0U);
    }

    TEST_F(RenderResourceRuntimeFixture,
           FailedReplacementPreservesCommittedContentAndRejectsStaleRevision)
    {
        const AssetId asset{142};
        const RenderResourceHandle handle =
            Reserve(asset, RenderResourceKind::Texture);
        ResourceUploadRequestRef initialOwner =
            CreateAndQueue(MakeTextureInfo(asset, handle));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();

        const RenderTextureResourceData* const initial =
            registry.ResolveTexture(handle);
        ASSERT_NE(initial, nullptr);
        RHITexture* const initialTexture = initial->texture.Get();
        const uint64 initialContentRevision =
            registry.GetContentRevision(handle);

        ResourceUploadRequestCreateInfo failed = MakeTextureInfo(asset, handle);
        failed.sequence = 143;
        failed.operation = RenderResourceContentOperation::Replace;
        failed.sourceRevision = 1;
        ResourceUploadRequestRef failedOwner = CreateAndQueue(std::move(failed));
        device.failContextCreation = true;
        EXPECT_EQ(DequeueAndProcess(),
                  RenderUploadProcessCode::ResourceCreationFailed);
        device.failContextCreation = false;

        const RenderResourceStatus failedStatus =
            gateway->QueryResourceStatus(handle);
        EXPECT_EQ(failedStatus.state, RenderResourcePublicState::GPUReady);
        EXPECT_EQ(failedStatus.failure,
                  RenderResourceFailureCode::ResourceCreationFailed);
        EXPECT_EQ(failedStatus.replacementState,
                  RenderResourceReplacementState::None);
        EXPECT_EQ(failedStatus.pendingSourceRevision, 0U);
        EXPECT_EQ(failedStatus.committedContentRevision,
                  initialContentRevision);
        ASSERT_NE(registry.ResolveTexture(handle), nullptr);
        EXPECT_EQ(registry.ResolveTexture(handle)->texture.Get(), initialTexture);
        EXPECT_EQ(registry.GetContentRevision(handle), initialContentRevision);
        EXPECT_EQ(registry.GetCommittedSourceRevision(handle), 0U);

        ResourceUploadRequestCreateInfo stale = MakeTextureInfo(asset, handle);
        stale.sequence = 144;
        stale.operation = RenderResourceContentOperation::Replace;
        stale.sourceRevision = 1;
        const ResourceUploadRequestCreateResult staleCreated =
            ResourceUploadRequest::Create(std::move(stale));
        ASSERT_EQ(staleCreated.code, ResourceUploadRequestCreateCode::Created);
        ASSERT_NE(staleCreated.request, nullptr);
        EXPECT_EQ(gateway->TryEnqueueUpload(staleCreated.request).code,
                  RenderUploadEnqueueCode::InvalidRequest);
        EXPECT_EQ(gateway->QueryResourceStatus(handle).state,
                  RenderResourcePublicState::GPUReady);
        ASSERT_NE(registry.ResolveTexture(handle), nullptr);
        EXPECT_EQ(registry.ResolveTexture(handle)->texture.Get(), initialTexture);
        EXPECT_EQ(registry.GetContentRevision(handle), initialContentRevision);

        ResourceUploadRequestCreateInfo retry = MakeTextureInfo(asset, handle);
        retry.sequence = 145;
        retry.operation = RenderResourceContentOperation::Replace;
        retry.sourceRevision = 2;
        ResourceUploadRequestRef retryOwner = CreateAndQueue(std::move(retry));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        EXPECT_EQ(registry.GetCommittedSourceRevision(handle), 2U);
        ASSERT_NE(registry.ResolveTexture(handle), nullptr);
        EXPECT_NE(registry.ResolveTexture(handle)->texture.Get(), initialTexture);
    }

    TEST_F(RenderResourceRuntimeFixture,
           CreateRevisionSeedsReplacementAdmissionHighWaterMark)
    {
        const AssetId asset{146};
        const RenderResourceHandle handle =
            Reserve(asset, RenderResourceKind::Texture);
        ResourceUploadRequestCreateInfo initial = MakeTextureInfo(asset, handle);
        initial.sourceRevision = 50;
        ResourceUploadRequestRef initialOwner =
            CreateAndQueue(std::move(initial));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();
        ASSERT_EQ(registry.GetCommittedSourceRevision(handle), 50U);

        ResourceUploadRequestCreateInfo stale = MakeTextureInfo(asset, handle);
        stale.sequence = 147;
        stale.operation = RenderResourceContentOperation::Replace;
        stale.sourceRevision = 1;
        const ResourceUploadRequestCreateResult staleCreated =
            ResourceUploadRequest::Create(std::move(stale));
        ASSERT_EQ(staleCreated.code, ResourceUploadRequestCreateCode::Created);
        ASSERT_NE(staleCreated.request, nullptr);
        EXPECT_EQ(gateway->TryEnqueueUpload(staleCreated.request).code,
                  RenderUploadEnqueueCode::InvalidRequest);
        const RenderResourceStatus status =
            gateway->QueryResourceStatus(handle);
        EXPECT_EQ(status.state, RenderResourcePublicState::GPUReady);
        EXPECT_EQ(status.replacementState,
                  RenderResourceReplacementState::None);
        EXPECT_EQ(registry.GetCommittedSourceRevision(handle), 50U);
    }

    TEST_F(RenderResourceRuntimeFixture,
           QueuedReplacementBecomesFailedWhenDeviceIsLost)
    {
        const AssetId asset{148};
        const RenderResourceHandle handle =
            Reserve(asset, RenderResourceKind::Texture);
        ResourceUploadRequestRef initialOwner =
            CreateAndQueue(MakeTextureInfo(asset, handle));
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        CompleteAndPoll();

        ResourceUploadRequestCreateInfo replacement =
            MakeTextureInfo(asset, handle);
        replacement.sequence = 149;
        replacement.operation = RenderResourceContentOperation::Replace;
        replacement.sourceRevision = 1;
        ResourceUploadRequestRef replacementOwner =
            CreateAndQueue(std::move(replacement));
        EXPECT_EQ(gateway->CancelPendingUploadsOnRenderThread(
                      RenderResourceFailureCode::DeviceLost),
                  1U);

        const RenderResourceStatus status =
            gateway->QueryResourceStatus(handle);
        EXPECT_EQ(status.state, RenderResourcePublicState::Failed);
        EXPECT_EQ(status.failure, RenderResourceFailureCode::DeviceLost);
        EXPECT_EQ(status.replacementState,
                  RenderResourceReplacementState::None);
    }

    TEST_F(RenderResourceRuntimeFixture, RenderDropsRequestBeforeTerminalPublication)
    {
        const AssetId asset{15};
        const RenderResourceHandle handle = Reserve(asset, RenderResourceKind::Mesh);
        ResourceUploadRequestRef updateOwner =
            CreateAndQueue(MakeMeshInfo(asset, handle));
        std::weak_ptr<const ResourceUploadRequest> weak = updateOwner;
        ASSERT_EQ(DequeueAndProcess(), RenderUploadProcessCode::Accepted);
        EXPECT_GT(updateOwner.use_count(), 1L);

        CompleteAndPoll();
        EXPECT_EQ(gateway->QueryResourceStatus(handle).state,
                  RenderResourcePublicState::GPUReady);
        EXPECT_EQ(updateOwner.use_count(), 1L);
        EXPECT_FALSE(weak.expired());
        updateOwner.reset();
        EXPECT_TRUE(weak.expired());
    }

    TEST_F(RenderResourceRuntimeFixture, RenderDropsFailedRequestBeforeTerminalPublication)
    {
        const AssetId asset{16};
        const RenderResourceHandle handle =
            Reserve(asset, RenderResourceKind::Mesh);
        ResourceUploadRequestRef updateOwner =
            CreateAndQueue(MakeMeshInfo(asset, handle));
        std::weak_ptr<const ResourceUploadRequest> weak = updateOwner;
        device.failContextCreation = true;

        EXPECT_EQ(DequeueAndProcess(),
                  RenderUploadProcessCode::ResourceCreationFailed);
        const RenderResourceStatus status =
            gateway->QueryResourceStatus(handle);
        EXPECT_EQ(status.state, RenderResourcePublicState::Failed);
        EXPECT_EQ(updateOwner.use_count(), 1L);
        EXPECT_FALSE(weak.expired());
        updateOwner.reset();
        EXPECT_TRUE(weak.expired());
    }

    TEST(RenderResourceRuntimeValidation, CompatibilityUploadWaitsIdleAndRecordsMode)
    {
        RenderTransportConfig config;
        config.statusSlotCapacity = 1024;
        RenderResourceGateway gateway(config);
        FakeDevice device(true);
        RenderSubmissionTracker tracker;
        RenderRetirementQueue retirement;
        RenderResourceRegistry registry;
        RenderUploadProcessor processor;
        ASSERT_TRUE(tracker.Initialize(&device));
        ASSERT_TRUE(retirement.Initialize(&tracker));
        ASSERT_TRUE(registry.Initialize(&gateway.GetStatusTable(),
                                        &retirement));
        ASSERT_TRUE(processor.Initialize(&device,
                                         &gateway.GetStatusTable(),
                                         &registry,
                                         &tracker));

        const AssetId asset{17};
        const RenderResourceReserveResult reserved =
            gateway.ReserveResource(asset, RenderResourceKind::Mesh);
        ASSERT_EQ(reserved.code, RenderResourceReserveCode::Reserved);
        ResourceUploadRequestCreateResult created =
            ResourceUploadRequest::Create(
                MakeMeshInfo(asset, reserved.handle));
        ASSERT_EQ(created.code, ResourceUploadRequestCreateCode::Created);
        ASSERT_EQ(gateway.TryEnqueueUpload(created.request).code,
                  RenderUploadEnqueueCode::Accepted);
        ASSERT_EQ(processor.ProcessUpload(gateway.TryDequeueUpload()),
                  RenderUploadProcessCode::Accepted);

        EXPECT_EQ(processor.PollCompletion(),
                  GPUCompletionStatus::CompatibilityWaitIdle);
        EXPECT_EQ(device.waitIdleCount, 1U);
        EXPECT_EQ(processor.GetStats().compatibilityWaits, 1U);
        EXPECT_EQ(gateway.QueryResourceStatus(reserved.handle).state,
                  RenderResourcePublicState::GPUReady);
        EXPECT_NE(registry.ResolveMesh(reserved.handle), nullptr);

        processor.Shutdown();
        registry.Shutdown();
        static_cast<void>(retirement.ForceDeviceLostTeardown());
        tracker.Shutdown();
    }

    TEST(RenderResourceRuntimeValidation,
         UploadWakeMayReenterPublicStatusQuery)
    {
        struct WakeContext
        {
            RenderResourceGateway* gateway = nullptr;
            RenderResourceHandle handle{};
            RenderResourceStatus observed{};
            bool invoked = false;
        } context;
        const auto wake = [](void* raw) noexcept
        {
            auto* wakeContext = static_cast<WakeContext*>(raw);
            wakeContext->observed = wakeContext->gateway->QueryResourceStatus(
                wakeContext->handle);
            wakeContext->invoked = true;
        };

        RenderTransportConfig config;
        config.statusSlotCapacity = 1024;
        RenderResourceGateway gateway(config, wake, &context);
        context.gateway = &gateway;
        const AssetId asset{18};
        const RenderResourceReserveResult reserved =
            gateway.ReserveResource(asset, RenderResourceKind::Texture);
        ASSERT_EQ(reserved.code, RenderResourceReserveCode::Reserved);
        context.handle = reserved.handle;
        ResourceUploadRequestCreateResult created =
            ResourceUploadRequest::Create(
                MakeTextureInfo(asset, reserved.handle));
        ASSERT_EQ(created.code, ResourceUploadRequestCreateCode::Created);

        EXPECT_EQ(gateway.TryEnqueueUpload(created.request).code,
                  RenderUploadEnqueueCode::Accepted);
        EXPECT_TRUE(context.invoked);
        EXPECT_EQ(context.observed.code, RenderResourceStatusCode::Current);
        EXPECT_EQ(context.observed.state,
                  RenderResourcePublicState::UploadQueued);
    }
} // namespace
} // namespace RVX
