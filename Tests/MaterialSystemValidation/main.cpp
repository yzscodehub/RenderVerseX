#include "Core/Core.h"
#include "Common/RenderRuntimeTestHarness.h"
#include "Material/TransparentMaterialBindingSnapshot.h"
#include "Render/Graph/ResourceViewCache.h"
#include "Render/Material/MaterialBinder.h"
#include "Render/Material/MaterialClassification.h"
#include "Render/Material/MaterialGPUEncoding.h"
#include "Render/Material/MaterialSystem.h"
#include "Resources/FrameConstantUploadArena.h"
#include "Resources/RecordingUploadCache.h"
#include "Resources/RenderResourceRegistry.h"
#include "Resources/RenderRetirementQueue.h"
#include "Resources/RenderSubmissionTracker.h"
#include "Resource/Loader/CookedTextureLoader.h"
#include "Resource/ResourceManager.h"
#include "Resource/Types/MaterialResource.h"
#include "Resource/Types/ShaderResource.h"
#include "Resource/Types/TextureResource.h"
#include "RHI/RHICommandContext.h"
#include "RHI/RHIDevice.h"
#include "RHI/RHIUpload.h"
#include "Geometry/Asset/Material.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

using namespace RVX;

namespace
{
    float EvaluateToonDiffuseQuantizationReference(
        float nDotL,
        float authoredBandCount)
    {
        const float bandCount = std::clamp(
            std::round(authoredBandCount), 1.0f, 64.0f);
        const float lit = std::clamp(nDotL, 0.0f, 1.0f);
        if (bandCount <= 1.0f)
        {
            return lit;
        }

        const float bandIndex = std::min(
            std::floor(lit * bandCount), bandCount - 1.0f);
        return bandIndex / (bandCount - 1.0f);
    }

    Resource::TextureHandle PrepareCookedTexture(
        const std::filesystem::path& path,
        std::string& outError)
    {
        Resource::CookedTextureLoader loader;
        Resource::ResourceLoadPreparationContext context;
        context.requestedPath = path.string();
        context.resolvedPath = path.string();
        context.assetKey = Resource::MakeAssetKey(
            context.requestedPath, Resource::ResourceType::Texture);
        context.resourceIdentityPath = context.assetKey.canonicalPath;
        context.rootResourceId = Resource::GenerateResourceId(
            context.resourceIdentityPath);

        Resource::PreparedResourceBundle bundle;
        Resource::ResourceLoadError error;
        if (!loader.Prepare(context, bundle, error))
        {
            outError = error.message;
            return {};
        }

        std::vector<Resource::IResource*> resources;
        resources.reserve(bundle.GetEntries().size());
        for (const Resource::PreparedResourceEntry& entry : bundle.GetEntries())
            resources.push_back(entry.resource.Get());
        Resource::ResourceCache publicationCache;
        if (!publicationCache.StorePreparedBatch(resources))
        {
            outError = "Could not publish prepared cooked texture bundle.";
            return {};
        }

        auto* texture = dynamic_cast<Resource::TextureResource*>(
            bundle.GetRoot().Get());
        if (!texture)
            outError = "Cooked texture bundle root has the wrong type.";
        return Resource::TextureHandle(texture);
    }

    class FakeBuffer final : public RHIBuffer
    {
    public:
        explicit FakeBuffer(const RHIBufferDesc& desc,
                            bool mapSucceeds = true,
                            bool commitSucceeds = true)
            : m_desc(desc)
            , m_storage(static_cast<size_t>(desc.size))
            , m_mapSucceeds(mapSucceeds)
            , m_commitSucceeds(commitSucceeds)
        {
        }

        uint64 GetSize() const override { return m_desc.size; }
        RHIBufferUsage GetUsage() const override { return m_desc.usage; }
        RHIMemoryType GetMemoryType() const override { return m_desc.memoryType; }
        uint32 GetStride() const override { return m_desc.stride; }
        const std::string& GetDebugName() const { return m_debugName; }

        void* Map() override
        {
            ++m_mapCount;
            if (!m_mapSucceeds || m_storage.empty() || m_isMapped)
                return nullptr;

            m_mappedStorage = m_storage;
            m_isMapped = true;
            return m_mappedStorage.data();
        }
        void Unmap() override
        {
            if (!m_isMapped)
            {
                return;
            }

            m_storage = std::move(m_mappedStorage);
            m_isMapped = false;
        }

        bool CommitMappedWrite() override
        {
            ++m_commitMappedWriteCount;
            if (!m_isMapped)
            {
                return false;
            }
            if (!m_commitSucceeds)
            {
                m_mappedStorage.clear();
                m_isMapped = false;
                return false;
            }

            m_storage = std::move(m_mappedStorage);
            m_isMapped = false;
            return true;
        }

        const std::vector<uint8>& GetStorage() const { return m_storage; }
        uint64 GetLastWriteOffset() const { return m_lastWriteOffset; }
        uint64 GetLastWriteSize() const { return m_lastWriteSize; }
        uint32 GetMapCount() const { return m_mapCount; }
        uint32 GetCommitMappedWriteCount() const { return m_commitMappedWriteCount; }
        void SetCommitSucceeds(bool succeeds) { m_commitSucceeds = succeeds; }

    private:
        RHIHostWriteReceipt CommitMappedWriteRangeImpl(uint64 offset, uint64 size) override
        {
            m_lastWriteOffset = offset;
            m_lastWriteSize = size;
            return RHIBuffer::CommitMappedWriteRangeImpl(offset, size);
        }

        uint64 m_lastWriteOffset = 0;
        uint64 m_lastWriteSize = 0;
        RHIBufferDesc m_desc;
        std::string m_debugName = m_desc.debugName ? m_desc.debugName : "";
        std::vector<uint8> m_storage;
        std::vector<uint8> m_mappedStorage;
        bool m_mapSucceeds = true;
        bool m_commitSucceeds = true;
        bool m_isMapped = false;
        uint32 m_mapCount = 0;
        uint32 m_commitMappedWriteCount = 0;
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
        RHITextureDimension GetDimension() const override { return m_desc.dimension; }
        RHISampleCount GetSampleCount() const override { return m_desc.sampleCount; }

    private:
        RHITextureDesc m_desc;
    };

    class FakeTextureView final : public RHITextureView
    {
    public:
        FakeTextureView(RHITexture* texture, const RHITextureViewDesc& desc)
            : RHITextureView(RHITextureRef(texture))
            , m_format(desc.format == RHIFormat::Unknown && texture ? texture->GetFormat() : desc.format)
            , m_range(desc.subresourceRange)
        {
        }

        RHIFormat GetFormat() const override { return m_format; }
        const RHISubresourceRange& GetSubresourceRange() const override { return m_range; }

    private:
        RHIFormat m_format = RHIFormat::Unknown;
        RHISubresourceRange m_range;
    };

    class FakeSampler final : public RHISampler
    {
    public:
        explicit FakeSampler(const RHISamplerDesc& desc)
            : m_desc(desc)
        {
        }

        const RHISamplerDesc& GetDesc() const { return m_desc; }

    private:
        RHISamplerDesc m_desc;
    };

    class FakeDescriptorSetLayout final : public RHIDescriptorSetLayout
    {
    public:
        explicit FakeDescriptorSetLayout(bool completeMaterialABI = false)
        {
            m_entries.push_back({0, RHIBindingType::DynamicUniformBuffer, RHIShaderStage::All, 1, true});
            if (completeMaterialABI)
            {
                for (uint32 index = 0; index < RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT; ++index)
                {
                    const auto slot = static_cast<MaterialUploadTextureSlot>(index);
                    m_entries.push_back({GetMaterialTextureDescriptorBinding(slot),
                        RHIBindingType::SampledTexture, RHIShaderStage::All, 1, false});
                    m_entries.push_back({GetMaterialSamplerDescriptorBinding(slot),
                        RHIBindingType::Sampler, RHIShaderStage::All, 1, false});
                }
                m_entries.push_back({RVX_MATERIAL_DESCRIPTOR_PARAMETER_TABLE_BINDING,
                    RHIBindingType::ShaderResourceBuffer, RHIShaderStage::All, 1, false});
                return;
            }
            m_entries.push_back({1, RHIBindingType::SampledTexture, RHIShaderStage::All, 1, false});
            m_entries.push_back({2, RHIBindingType::SampledTexture, RHIShaderStage::All, 1, false});
            m_entries.push_back({3, RHIBindingType::SampledTexture, RHIShaderStage::All, 1, false});
            m_entries.push_back({4, RHIBindingType::SampledTexture, RHIShaderStage::All, 1, false});
            m_entries.push_back({5, RHIBindingType::SampledTexture, RHIShaderStage::All, 1, false});
            m_entries.push_back({6, RHIBindingType::SampledTexture, RHIShaderStage::All, 1, false});
            m_entries.push_back({7, RHIBindingType::SampledTexture, RHIShaderStage::All, 1, false});
            m_entries.push_back({8, RHIBindingType::SampledTexture, RHIShaderStage::All, 1, false});
            m_entries.push_back({9, RHIBindingType::Sampler, RHIShaderStage::All, 1, false});
            m_entries.push_back({10, RHIBindingType::Sampler, RHIShaderStage::All, 1, false});
            m_entries.push_back({11, RHIBindingType::Sampler, RHIShaderStage::All, 1, false});
            m_entries.push_back({12, RHIBindingType::Sampler, RHIShaderStage::All, 1, false});
            m_entries.push_back({13, RHIBindingType::Sampler, RHIShaderStage::All, 1, false});
            m_entries.push_back({14, RHIBindingType::Sampler, RHIShaderStage::All, 1, false});
            m_entries.push_back({15, RHIBindingType::Sampler, RHIShaderStage::All, 1, false});
            m_entries.push_back({16, RHIBindingType::Sampler, RHIShaderStage::All, 1, false});
            m_entries.push_back({17, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::All, 1, false});
        }

        const std::vector<RHIBindingLayoutEntry>& GetEntries() const override { return m_entries; }

    private:
        std::vector<RHIBindingLayoutEntry> m_entries;
    };

    class FakeDescriptorSet final : public RHIDescriptorSet
    {
    public:
        explicit FakeDescriptorSet(const RHIDescriptorSetDesc& desc)
            : RHIDescriptorSet(desc), bindings(desc.bindings)
        {
        }

        bool Update(const std::vector<RHIDescriptorBinding>& newBindings) override
        {
            bindings = newBindings;
            return true;
        }

        const RHIDescriptorBinding* FindBinding(uint32 binding) const
        {
            for (const RHIDescriptorBinding& entry : bindings)
            {
                if (entry.binding == binding)
                    return &entry;
            }
            return nullptr;
        }

        std::vector<RHIDescriptorBinding> bindings;
    };

    class FakeStagingBuffer final : public RHIStagingBuffer
    {
    public:
        explicit FakeStagingBuffer(const RHIStagingBufferDesc& desc)
            : m_desc(desc)
        {
            RHIBufferDesc bufferDesc;
            bufferDesc.size = desc.size;
            bufferDesc.usage = RHIBufferUsage::CopySrc;
            bufferDesc.memoryType = RHIMemoryType::Upload;
            bufferDesc.debugName = desc.debugName;
            m_buffer = RHIBufferRef(new FakeBuffer(bufferDesc));
        }

        void* Map(uint64 offset = 0, uint64 size = RVX_WHOLE_SIZE) override
        {
            (void)size;
            auto* fakeBuffer = static_cast<FakeBuffer*>(m_buffer.Get());
            auto* storage = fakeBuffer->GetStorage().data();
            return const_cast<uint8*>(storage + offset);
        }

        void Unmap() override {}
        uint64 GetSize() const override { return m_desc.size; }
        RHIBuffer* GetBuffer() const override { return m_buffer.Get(); }

    private:
        RHIStagingBufferDesc m_desc;
        RHIBufferRef m_buffer;
    };

    class FakeCommandContext final : public RHICommandContext
    {
    public:
        explicit FakeCommandContext(
            RHICommandQueueType queueType = RHICommandQueueType::Graphics)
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
        void TextureBarrier(const RHITextureBarrier&) override { ++textureBarrierCount; }
        void Barriers(std::span<const RHIBufferBarrier>, std::span<const RHITextureBarrier>) override {}
        void BeginBarrier(const RHIBufferBarrier&) override {}
        void BeginBarrier(const RHITextureBarrier&) override {}
        void EndBarrier(const RHIBufferBarrier&) override {}
        void EndBarrier(const RHITextureBarrier&) override {}
        void BeginRenderPass(const RHIRenderPassDesc&) override {}
        void EndRenderPass() override {}
        void SetPipeline(RHIPipeline*) override {}
        void SetVertexBuffer(uint32, RHIBuffer*, uint64 = 0) override {}
        void SetVertexBuffers(uint32, std::span<RHIBuffer* const>, std::span<const uint64> = {}) override {}
        void SetIndexBuffer(RHIBuffer*, RHIFormat, uint64 = 0) override {}
        void SetDescriptorSet(uint32, RHIDescriptorSet*, std::span<const uint32> = {}) override {}
        void SetPushConstants(const void*, uint32, uint32 = 0) override {}
        void SetViewport(const RHIViewport&) override {}
        void SetViewports(std::span<const RHIViewport>) override {}
        void SetScissor(const RHIRect&) override {}
        void SetScissors(std::span<const RHIRect>) override {}
        void Draw(uint32, uint32 = 1, uint32 = 0, uint32 = 0) override {}
        void DrawIndexed(uint32, uint32 = 1, uint32 = 0, int32 = 0, uint32 = 0) override {}
        void DrawIndirect(RHIBuffer*, uint64, uint32, uint32) override {}
        void DrawIndexedIndirect(RHIBuffer*, uint64, uint32, uint32) override {}
        void Dispatch(uint32, uint32, uint32) override {}
        void DispatchIndirect(RHIBuffer*, uint64) override {}
        void CopyBuffer(RHIBuffer*, RHIBuffer*, uint64, uint64, uint64) override {}
        void CopyTexture(RHITexture*, RHITexture*, const RHITextureCopyDesc& = {}) override {}
        void CopyBufferToTexture(RHIBuffer*, RHITexture*, const RHIBufferTextureCopyDesc&) override
        {
            ++copyBufferToTextureCount;
        }
        void CopyTextureToBuffer(RHITexture*, RHIBuffer*, const RHIBufferTextureCopyDesc&) override {}
        void BeginQuery(RHIQueryPool*, uint32) override {}
        void EndQuery(RHIQueryPool*, uint32) override {}
        void WriteTimestamp(RHIQueryPool*, uint32) override {}
        void ResolveQueries(RHIQueryPool*, uint32, uint32, RHIBuffer*, uint64) override {}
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
        uint32 textureBarrierCount = 0;
        uint32 copyBufferToTextureCount = 0;

    private:
        RHICommandQueueType m_queueType = RHICommandQueueType::Graphics;
    };

    class FakeFence final : public RHIFence
    {
    public:
        explicit FakeFence(uint64 initialValue)
            : m_completedValue(initialValue)
        {
        }

        uint64 GetCompletedValue() const override
        {
            ++m_queryCount;
            return m_completedValue;
        }
        uint64 GetQueryCount() const { return m_queryCount; }
        void Signal(uint64 value) override { m_completedValue = value; }
        void SignalOnQueue(uint64 value, RHICommandQueueType) override { m_completedValue = value; }
        void Wait(uint64 value, uint64 = UINT64_MAX) override { m_completedValue = value; }

    private:
        uint64 m_completedValue = 0;
        mutable uint64 m_queryCount = 0;
    };

    class FakeDevice final : public IRHIDevice
    {
    public:
        FakeDevice()
        {
            capabilities.backendType = RHIBackendType::DX12;
            capabilities.adapterName = "MaterialSystemValidation";
            capabilities.driverVersion = "1";
            capabilities.supportsComputePipeline = true;
            capabilities.supportsDescriptorSets = true;
            capabilities.supportsDynamicDescriptorOffsets = true;
            capabilities.maxDescriptorSets = 4;
            capabilities.supportsExplicitResourceBarriers = true;
            capabilities.supportsDefaultQueueFenceSignal = true;
            capabilities.supportsExplicitQueueFenceSignal = true;
            capabilities.supportsAsyncCompute = true;
            capabilities.dx12.resourceBindingTier = 2;
            capabilities.queueTopology.completionMode =
                RHIQueueCompletionMode::NativeTimeline;
            capabilities.queueTopology.logicalQueueDomains = {
                GPUQueueDomain::Graphics,
                GPUQueueDomain::Compute,
                GPUQueueDomain::Copy};
            capabilities.queueTopology.activeDomainCount = 3;
        }

        RHIDeviceRuntimeStatus QueryRuntimeStatus() const noexcept override
        {
            ++runtimeQueries;
            return runtimeStatus;
        }

        RHIBufferRef CreateBuffer(const RHIBufferDesc& desc) override
        {
            ++createdBufferCount;
            if (createdBufferCount == throwOnBufferCreation)
                throw std::runtime_error("Simulated page creation failure");
            if (failBufferCreation)
                return nullptr;

            auto buffer = RHIBufferRef(new FakeBuffer(
                desc, bufferMapSucceeds, bufferCommitSucceeds));
            lastCreatedBuffer = static_cast<FakeBuffer*>(buffer.Get());
            retainedBuffers.push_back(buffer);
            return buffer;
        }

        RHITextureRef CreateTexture(const RHITextureDesc& desc) override
        {
            ++createdTextureCount;
            return RHITextureRef(new FakeTexture(desc));
        }

        RHITextureViewRef CreateTextureView(RHITexture* texture, const RHITextureViewDesc& desc = {}) override
        {
            ++createdTextureViewCount;
            return RHITextureViewRef(new FakeTextureView(texture, desc));
        }

        RHISamplerRef CreateSampler(const RHISamplerDesc& desc) override
        {
            ++createdSamplerCount;
            createdSamplerDescs.push_back(desc);
            return RHISamplerRef(new FakeSampler(desc));
        }

        RHIShaderRef CreateShader(const RHIShaderDesc&) override { return nullptr; }
        RHIHeapRef CreateHeap(const RHIHeapDesc&) override { return nullptr; }
        RHITextureRef CreatePlacedTexture(RHIHeap*, uint64, const RHITextureDesc&) override { return nullptr; }
        RHIBufferRef CreatePlacedBuffer(RHIHeap*, uint64, const RHIBufferDesc&) override { return nullptr; }
        MemoryRequirements GetTextureMemoryRequirements(const RHITextureDesc&) override { return {}; }
        MemoryRequirements GetBufferMemoryRequirements(const RHIBufferDesc&) override { return {}; }
        RHIDescriptorSetLayoutRef CreateDescriptorSetLayout(const RHIDescriptorSetLayoutDesc&) override { return nullptr; }
        RHIPipelineLayoutRef CreatePipelineLayout(const RHIPipelineLayoutDesc&) override { return nullptr; }
        RHIPipelineRef CreateGraphicsPipeline(const RHIGraphicsPipelineDesc&) override { return nullptr; }
        RHIPipelineRef CreateComputePipeline(const RHIComputePipelineDesc&) override { return nullptr; }

        RHIDescriptorSetRef CreateDescriptorSet(const RHIDescriptorSetDesc& desc) override
        {
            ++createdDescriptorSetCount;
            if (failDescriptorSetCreation)
                return nullptr;

            return RHIDescriptorSetRef(new FakeDescriptorSet(desc));
        }

        RHIQueryPoolRef CreateQueryPool(const RHIQueryPoolDesc&) override { return nullptr; }

        RHICommandContextRef CreateCommandContext(RHICommandQueueType type) override
        {
            ++createdCommandContextCount;
            lastCommandQueueType = type;
            auto context = RHICommandContextRef(new FakeCommandContext(type));
            lastCommandContext = static_cast<FakeCommandContext*>(context.Get());
            return context;
        }

        uint64 SubmitCommandContext(RHICommandContext*, RHIFence* signalFence = nullptr) override
        {
            ++submittedCommandContextCount;
            if (!signalFence)
                return 0;

            const uint64 value = m_nextFenceValue++;
            if (!deferFenceCompletion)
            {
                signalFence->Signal(value);
            }
            return value;
        }

        uint64 SubmitCommandContexts(std::span<RHICommandContext* const>, RHIFence* signalFence = nullptr) override
        {
            return SubmitCommandContext(nullptr, signalFence);
        }

        // A replacement tracker owns independent fences, even on one device.
        void RestartSubmissionValuesForNewTracker() { m_nextFenceValue = 1; }

        RHISwapChainRef CreateSwapChain(const RHISwapChainDesc&) override { return nullptr; }

        RHIFenceRef CreateFence(uint64 initialValue = 0) override
        {
            ++createdFenceCount;
            retainedFences.push_back(RHIFenceRef(new FakeFence(initialValue)));
            return retainedFences.back();
        }

        void WaitForFence(RHIFence* fence, uint64 value) override
        {
            if (fence)
                fence->Wait(value);
        }

        void WaitIdle() override
        {
            ++waitIdleCount;
        }

        void BeginFrame() override {}
        void EndFrame() override {}
        uint32 GetCurrentFrameIndex() const override { return 0; }

        RHIStagingBufferRef CreateStagingBuffer(const RHIStagingBufferDesc& desc) override
        {
            ++createdStagingBufferCount;
            return RHIStagingBufferRef(new FakeStagingBuffer(desc));
        }

        RHIRingBufferRef CreateRingBuffer(const RHIRingBufferDesc&) override { return nullptr; }
        RHIMemoryStats GetMemoryStats() const override { return {}; }
        void BeginResourceGroup(const char*) override {}
        void EndResourceGroup() override {}
        const RHICapabilities& GetCapabilities() const override { return capabilities; }
        RHIBackendType GetBackendType() const override { return backendType; }

        FakeBuffer* FindBuffer(const std::string& debugName) const
        {
            for (const RHIBufferRef& buffer : retainedBuffers)
            {
                auto* fakeBuffer = static_cast<FakeBuffer*>(buffer.Get());
                if (fakeBuffer && fakeBuffer->GetDebugName() == debugName)
                    return fakeBuffer;
            }
            return nullptr;
        }

        mutable uint32 runtimeQueries = 0;
        RHIDeviceRuntimeStatus runtimeStatus = RHIDeviceRuntimeStatus::Ready;
        uint32 createdBufferCount = 0;
        uint32 throwOnBufferCreation = 0;
        uint32 createdTextureCount = 0;
        uint32 createdTextureViewCount = 0;
        uint32 createdSamplerCount = 0;
        uint32 createdDescriptorSetCount = 0;
        uint32 createdCommandContextCount = 0;
        uint32 submittedCommandContextCount = 0;
        uint32 createdStagingBufferCount = 0;
        uint32 createdFenceCount = 0;
        uint32 waitIdleCount = 0;
        bool failBufferCreation = false;
        bool failDescriptorSetCreation = false;
        bool bufferMapSucceeds = true;
        bool bufferCommitSucceeds = true;
        bool deferFenceCompletion = false;
        RHIBackendType backendType = RHIBackendType::DX12;
        RHICommandQueueType lastCommandQueueType = RHICommandQueueType::Graphics;
        FakeCommandContext* lastCommandContext = nullptr;
        FakeBuffer* lastCreatedBuffer = nullptr;
        std::vector<RHIBufferRef> retainedBuffers;
        std::vector<RHISamplerDesc> createdSamplerDescs;
        std::vector<RHIFenceRef> retainedFences;
        RHICapabilities capabilities;

    private:
        uint64 m_nextFenceValue = 1;
    };

    class LogEnvironment final : public ::testing::Environment
    {
    public:
        void SetUp() override
        {
            Log::Initialize();
        }

        void TearDown() override
        {
            Log::Shutdown();
        }
    };

    [[maybe_unused]] ::testing::Environment* const g_logEnvironment =
        ::testing::AddGlobalTestEnvironment(new LogEnvironment());

    Resource::TextureHandle CreateTextureResource(Resource::ResourceId id,
                                                  Resource::TextureFormat format = Resource::TextureFormat::RGBA8,
                                                  std::vector<uint8> pixels = {255, 255, 255, 255})
    {
        auto* texture = new Resource::TextureResource();
        texture->SetId(id);
        texture->SetName("MaterialSystemTexture");

        Resource::TextureMetadata metadata;
        metadata.width = 1;
        metadata.height = 1;
        metadata.format = format;
        metadata.isSRGB = false;

        texture->SetData(std::move(pixels), metadata);
        return Resource::TextureHandle(texture);
    }

    Resource::TextureHandle CreateIBLCubemapResource(Resource::ResourceId id, uint32 mipLevels = 1)
    {
        Resource::TextureMetadata metadata;
        metadata.width = 1;
        metadata.height = 1;
        metadata.mipLevels = std::max(1u, mipLevels);
        metadata.arrayLayers = 6;
        metadata.format = Resource::TextureFormat::RGBA8;
        metadata.isCubemap = true;
        metadata.isSRGB = false;

        const size_t dataSize = static_cast<size_t>(metadata.arrayLayers) *
                                static_cast<size_t>(metadata.mipLevels) *
                                4u;
        std::vector<uint8> pixels(dataSize, 0);
        auto* texture = new Resource::TextureResource();
        texture->SetId(id);
        texture->SetName("MaterialSystemIBLCubemap");
        texture->SetData(std::move(pixels), metadata);
        return Resource::TextureHandle(texture);
    }

    Resource::TextureHandle CreateIBLBRDFLUTResource(Resource::ResourceId id)
    {
        return CreateTextureResource(id, Resource::TextureFormat::RGBA8, {0, 0, 0, 255});
    }

    class TestShaderResource final : public Resource::ShaderResource
    {
    public:
        void MarkLoaded()
        {
            SetState(Resource::ResourceState::Loaded);
        }
    };

    Resource::ShaderHandle CreateShaderResource(Resource::ResourceId id,
                                                bool validContract = true)
    {
        auto* shader = new TestShaderResource();
        shader->SetId(id);
        shader->SetName("MaterialSystemShader");

        Resource::ShaderMetadata metadata;
        metadata.sourcePath = validContract ? "Shaders/Material.ps.hlsl" : "";
        metadata.backend = Resource::ShaderBackendType::DX12;
        metadata.stage = Resource::ShaderStage::Pixel;
        metadata.entryPoint = "main";
        metadata.targetProfile = "ps_6_0";
        metadata.sourceHash = 0x12345678ull;
        metadata.reflectionResourceCount = 4;

        shader->SetData({0x44, 0x58, 0x42, 0x43}, "", "", metadata);
        shader->MarkLoaded();
        return Resource::ShaderHandle(shader);
    }

    std::string ReadTextFile(const std::filesystem::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return {};
        }

        return std::string(std::istreambuf_iterator<char>(file),
                           std::istreambuf_iterator<char>());
    }

    const char* ToCookedTextureFormatString(Resource::TextureFormat format)
    {
        switch (format)
        {
            case Resource::TextureFormat::BC1: return "BC1";
            case Resource::TextureFormat::BC3: return "BC3";
            case Resource::TextureFormat::BC5: return "BC5";
            default:                           return "RGBA8";
        }
    }

    const char* ToCookedTextureUsageString(Resource::TextureUsage usage)
    {
        switch (usage)
        {
            case Resource::TextureUsage::Normal: return "Normal";
            case Resource::TextureUsage::Data:   return "Data";
            case Resource::TextureUsage::Color:
            default:                             return "Color";
        }
    }

    std::filesystem::path WriteCookedTextureArtifact(const std::string& name,
                                                     Resource::TextureFormat format,
                                                     Resource::TextureUsage usage,
                                                     bool isSRGB,
                                                     const std::vector<uint8>& payload)
    {
        const std::filesystem::path path =
            std::filesystem::temp_directory_path() / (name + ".rva");

        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << "RVX_TEXTURE_PREBAKE_V1\n";
        file << "width=4\n";
        file << "height=4\n";
        file << "depth=1\n";
        file << "mipLevels=1\n";
        file << "arrayLayers=1\n";
        file << "format=" << ToCookedTextureFormatString(format) << "\n";
        file << "usage=" << ToCookedTextureUsageString(usage) << "\n";
        file << "srgb=" << (isSRGB ? 1 : 0) << "\n";
        file << "dataSize=" << payload.size() << "\n";
        file << "compression=" << ToCookedTextureFormatString(format) << "\n";
        file << "RVX_TEXTURE_DATA_BEGIN\n";
        file.write(reinterpret_cast<const char*>(payload.data()),
                   static_cast<std::streamsize>(payload.size()));
        file << "\nRVX_TEXTURE_PREBAKE_END\n";

        return path;
    }

    class ScopedTempFiles final
    {
    public:
        std::filesystem::path Track(std::filesystem::path path)
        {
            m_paths.push_back(path);
            return path;
        }

        ~ScopedTempFiles()
        {
            for (const std::filesystem::path& path : m_paths)
            {
                std::error_code error;
                std::filesystem::remove(path, error);
            }
        }

    private:
        std::vector<std::filesystem::path> m_paths;
    };

    void ConfigureMaterialWithAlbedo(Resource::MaterialResource& materialResource,
                                     const Resource::TextureHandle& albedo)
    {
        materialResource.SetId(201);
        materialResource.SetName("TestMaterialResource");
        materialResource.SetMaterialData(std::make_shared<Material>());
        materialResource.SetTexture("albedo", albedo);
    }

    void ConfigureMaterialWithAllTextures(Resource::MaterialResource& materialResource,
                                          const Resource::TextureHandle& texture)
    {
        materialResource.SetId(202);
        materialResource.SetName("FullyTexturedMaterialResource");
        materialResource.SetMaterialData(std::make_shared<Material>("FullyTexturedMaterialResource"));
        materialResource.SetTexture("albedo", texture);
        materialResource.SetTexture("normal", texture);
        materialResource.SetTexture("metallic_roughness", texture);
        materialResource.SetTexture("ao", texture);
        materialResource.SetTexture("emissive", texture);
    }

    const RHIDescriptorBinding* FindBinding(const RHIDescriptorSet* descriptorSet, uint32 binding)
    {
        const auto* fakeSet = static_cast<const FakeDescriptorSet*>(descriptorSet);
        return fakeSet ? fakeSet->FindBinding(binding) : nullptr;
    }

    bool Contains(const std::string& text, const char* expected)
    {
        return text.find(expected) != std::string::npos;
    }

    MaterialGPUConstants ReadMaterialConstants(const FakeBuffer& buffer)
    {
        MaterialGPUConstants constants;
        const std::vector<uint8>& storage = buffer.GetStorage();
        EXPECT_GE(storage.size(), sizeof(MaterialGPUConstants));
        std::memcpy(&constants, storage.data(), sizeof(MaterialGPUConstants));
        return constants;
    }

    MaterialSourceData MakeMaterialSourceData(const Material& material)
    {
        MaterialSourceData source;
        source.baseColorFactor = material.GetBaseColor();
        source.metallicFactor = material.GetMetallicFactor();
        source.roughnessFactor = material.GetRoughnessFactor();
        source.normalScale = material.GetNormalScale();
        source.occlusionStrength = material.GetOcclusionStrength();
        source.emissiveColor = material.GetEmissiveColor();
        source.emissiveStrength = material.GetEmissiveStrength();
        source.alphaCutoff = material.GetAlphaCutoff();
        source.doubleSided = material.IsDoubleSided();

        if (material.GetBaseColorTexture())
            source.textureFlags |= static_cast<uint32>(MaterialTextureFlags::HasBaseColor);
        if (material.GetNormalTexture())
            source.textureFlags |= static_cast<uint32>(MaterialTextureFlags::HasNormal);
        if (material.GetMetallicRoughnessTexture())
            source.textureFlags |= static_cast<uint32>(MaterialTextureFlags::HasMetallicRoughness);
        if (material.GetOcclusionTexture())
            source.textureFlags |= static_cast<uint32>(MaterialTextureFlags::HasOcclusion);
        if (material.GetEmissiveTexture())
            source.textureFlags |= static_cast<uint32>(MaterialTextureFlags::HasEmissive);

        switch (material.GetAlphaMode())
        {
        case Material::AlphaMode::Opaque:
            source.alphaMode = MaterialSourceAlphaMode::Opaque;
            break;
        case Material::AlphaMode::Mask:
            source.alphaMode = MaterialSourceAlphaMode::Mask;
            break;
        case Material::AlphaMode::Blend:
            source.alphaMode = MaterialSourceAlphaMode::Blend;
            break;
        }

        switch (material.GetWorkflow())
        {
        case MaterialWorkflow::MetallicRoughness:
            source.workflow = MaterialSourceWorkflow::MetallicRoughness;
            break;
        case MaterialWorkflow::SpecularGlossiness:
            source.workflow = MaterialSourceWorkflow::SpecularGlossiness;
            break;
        case MaterialWorkflow::Unlit:
            source.workflow = MaterialSourceWorkflow::Unlit;
            break;
        }

        return source;
    }

    TEST(FrameConstantUploadArenaValidation,
         Slots8191And8192UseDifferentPagesAndPreserveRecordedBytes)
    {
        FakeDevice device;
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 8192, "FrameConstantArenaTest"));

        FrameConstantUploadAllocation slot8191;
        FrameConstantUploadAllocation slot8192;
        for (uint32 index = 0; index != 8193; ++index)
        {
            const uint32 marker = 0xA0000000u + index;
            FrameConstantUploadAllocation allocation;
            ASSERT_TRUE(arena.Allocate(&marker, sizeof(marker), allocation));
            if (index == 8191)
            {
                slot8191 = allocation;
            }
            else if (index == 8192)
            {
                slot8192 = allocation;
            }
        }

        ASSERT_TRUE(slot8191.IsValid());
        ASSERT_TRUE(slot8192.IsValid());
        EXPECT_NE(slot8191.pageIdentity, slot8192.pageIdentity);
        EXPECT_GT(slot8191.dynamicOffset, 0u);
        EXPECT_EQ(0u, slot8192.dynamicOffset);
        const auto* firstPage = static_cast<const FakeBuffer*>(slot8191.buffer.Get());
        ASSERT_NE(nullptr, firstPage);
        const std::vector<uint8>& firstPageBytes = firstPage->GetStorage();
        uint32 retainedMarker = 0;
        std::memcpy(&retainedMarker,
                    firstPageBytes.data() + slot8191.dynamicOffset,
                    sizeof(retainedMarker));
        EXPECT_EQ(0xA0001FFFu, retainedMarker);
    }

    TEST(FrameConstantUploadArenaValidation,
         NonzeroRangeClearsOnlySlotPaddingAndPreservesAdjacentSlots)
    {
        FakeDevice device;
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 3, "RecordingPageRanges"));
        std::array<uint8, 256> full;
        full.fill(0xA5);
        FrameConstantUploadAllocation allocation;
        for (uint32 slot = 0; slot < 3; ++slot)
        {
            ASSERT_TRUE(arena.Allocate(full.data(), full.size(), allocation));
        }
        arena.ReleaseUnsubmittedFrame();
        ASSERT_TRUE(arena.Allocate(full.data(), full.size(), allocation));
        const uint32 marker = 0x12345678;
        ASSERT_TRUE(arena.Allocate(&marker, sizeof(marker), allocation));
        const auto* buffer = static_cast<const FakeBuffer*>(allocation.buffer.Get());
        ASSERT_NE(nullptr, buffer);
        EXPECT_EQ(256u, allocation.dynamicOffset);
        EXPECT_EQ(256u, buffer->GetLastWriteOffset());
        EXPECT_EQ(256u, buffer->GetLastWriteSize());
        const auto& bytes = buffer->GetStorage();
        ASSERT_EQ(768u, bytes.size());
        EXPECT_EQ(0, std::memcmp(bytes.data(), full.data(), full.size()));
        EXPECT_EQ(0, std::memcmp(bytes.data() + 256, &marker, sizeof(marker)));
        EXPECT_TRUE(std::all_of(bytes.begin() + 256 + sizeof(marker), bytes.begin() + 512,
                                [](uint8 value) { return value == 0; }));
        EXPECT_EQ(0, std::memcmp(bytes.data() + 512, full.data(), full.size()));
    }

    TEST(FrameConstantUploadArenaValidation, BatchMatchesIndividualSlotsWithOnePublicationPerPage)
    {
        FakeDevice device;
        FakeDevice referenceDevice;
        FrameConstantUploadArena arena;
        FrameConstantUploadArena reference;
        ASSERT_TRUE(arena.Initialize(&device, 256, 3, "BatchPages"));
        ASSERT_TRUE(reference.Initialize(&referenceDevice, 256, 3, "IndividualPages"));
        const uint32 marker = 0xBAADF00D;
        FrameConstantUploadAllocation prefix;
        FrameConstantUploadAllocation single;
        ASSERT_TRUE(arena.Allocate(&marker, sizeof(marker), prefix));
        ASSERT_TRUE(reference.Allocate(&marker, sizeof(marker), single));
        const uint32 before = device.runtimeQueries;
        const uint32 values[] = {11, 22, 33, 44, 55, 66, 77};
        std::vector<FrameConstantUploadAllocation> batch;
        ASSERT_TRUE(arena.AllocateBatch(values, sizeof(uint32), 7, batch));
        ASSERT_EQ(7u, batch.size());
        EXPECT_EQ(3u, device.runtimeQueries - before);
        EXPECT_EQ(3u, arena.GetPageCount());
        ASSERT_EQ(3u, device.retainedBuffers.size());
        for (uint32 i = 0; i < batch.size(); ++i)
        {
            ASSERT_TRUE(reference.Allocate(&values[i], sizeof(uint32), single));
            ASSERT_TRUE(batch[i].IsValid());
            EXPECT_EQ(single.pageIdentity, batch[i].pageIdentity);
            EXPECT_EQ(single.slot, batch[i].slot);
            EXPECT_EQ(single.dynamicOffset, batch[i].dynamicOffset);
            EXPECT_EQ(device.retainedBuffers[(i + 1) / 3].Get(), batch[i].buffer.Get());
        }
        ASSERT_EQ(3u, referenceDevice.retainedBuffers.size());
        for (uint32 page = 0; page < 3; ++page)
        {
            const auto* actual = static_cast<const FakeBuffer*>(device.retainedBuffers[page].Get());
            const auto* expected = static_cast<const FakeBuffer*>(referenceDevice.retainedBuffers[page].Get());
            EXPECT_EQ(expected->GetStorage(), actual->GetStorage());
            EXPECT_EQ(page == 0 ? 2u : 1u, actual->GetMapCount());
            EXPECT_EQ(actual->GetMapCount(), actual->GetCommitMappedWriteCount());
            EXPECT_EQ(page == 0 ? 256u : 0u, actual->GetLastWriteOffset());
            EXPECT_EQ(page == 1 ? 768u : 512u, actual->GetLastWriteSize());
        }
        ASSERT_TRUE(arena.Allocate(&marker, sizeof(marker), single));
        EXPECT_EQ(batch.back().pageIdentity, single.pageIdentity);
        EXPECT_EQ(2u, single.slot);
        EXPECT_EQ(prefix.buffer.Get(), batch.front().buffer.Get());
    }

    TEST(FrameConstantUploadArenaValidation, BatchClearsReusedPaddingAndRetainsPublishedBuffers)
    {
        FakeDevice device;
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 4, "BatchPadding"));
        std::array<uint8, 1024> full;
        full.fill(0xD7);
        std::vector<FrameConstantUploadAllocation> batch;
        ASSERT_TRUE(arena.AllocateBatch(full.data(), 256, 4, batch));
        ASSERT_EQ(4u, batch.size());
        const auto* buffer = static_cast<const FakeBuffer*>(batch.front().buffer.Get());
        EXPECT_EQ(1u, buffer->GetMapCount());
        EXPECT_EQ(1u, buffer->GetCommitMappedWriteCount());
        EXPECT_EQ(0, std::memcmp(buffer->GetStorage().data(), full.data(), full.size()));
        arena.ReleaseUnsubmittedFrame();
        const uint8 records[] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
        ASSERT_TRUE(arena.AllocateBatch(records, 3, 3, batch));
        ASSERT_EQ(3u, batch.size());
        EXPECT_EQ(2u, buffer->GetMapCount());
        EXPECT_EQ(2u, buffer->GetCommitMappedWriteCount());
        EXPECT_EQ(768u, buffer->GetLastWriteSize());
        ASSERT_EQ(buffer, batch.front().buffer.Get());
        arena.Shutdown();
        device.retainedBuffers.clear();
        ASSERT_EQ(3u, buffer->GetRefCount());
        const auto& bytes = buffer->GetStorage();
        for (size_t i = 0; i < 3; ++i)
        {
            const uint8* slot = bytes.data() + i * 256;
            EXPECT_EQ(0, std::memcmp(slot, records + i * 3, 3));
            EXPECT_TRUE(std::all_of(slot + 3, slot + 256, [](uint8 b) { return b == 0; }));
        }
        EXPECT_EQ(0, std::memcmp(bytes.data() + 768, full.data(), 256));
    }

    TEST(RecordingUploadCacheValidation, WaitsForCompletionAndIndependentSnapshotRelease)
    {
        FakeDevice device;
        device.deferFenceCompletion = true;
        RenderSubmissionTracker tracker;
        ASSERT_TRUE(tracker.Initialize(&device));
        RecordingUploadCache cache;
        cache.SetTracker(&tracker);
        RHIBufferDesc desc;
        desc.memoryType = RHIMemoryType::Upload;
        desc.usage = RHIBufferUsage::Constant;
        desc.size = 256;
        desc.debugName = "RecordingTest";

        auto first = cache.Acquire(device, desc);
        auto held = cache.Acquire(device, desc);
        ASSERT_TRUE(first && held);
        const auto firstId = first->GetResourceInstanceId();
        const auto heldId = held->GetResourceInstanceId();
        ASSERT_NE(firstId, heldId);
        FakeCommandContext context;
        const auto point = tracker.Submit(&context);
        GPUCompletionToken token;
        ASSERT_TRUE(InsertGPUCompletionPoint(token, point));
        ASSERT_TRUE(cache.Submit(token));
        first.Reset();
        device.retainedBuffers.clear();
        cache.Poll();
        auto pending = cache.Acquire(device, desc);
        ASSERT_TRUE(pending);
        EXPECT_NE(firstId, pending->GetResourceInstanceId());
        cache.Abort();
        ASSERT_FALSE(device.retainedFences.empty());
        static_cast<FakeFence*>(device.retainedFences.front().Get())->Signal(point.value);
        cache.Poll();
        auto recycled = cache.Acquire(device, desc);
        ASSERT_TRUE(recycled);
        EXPECT_EQ(firstId, recycled->GetResourceInstanceId());
        auto extra = cache.Acquire(device, desc);
        ASSERT_TRUE(extra);
        EXPECT_NE(heldId, extra->GetResourceInstanceId());
        held.Reset();
        auto released = cache.Acquire(device, desc);
        ASSERT_TRUE(released);
        EXPECT_EQ(heldId, released->GetResourceInstanceId());
        EXPECT_FALSE(cache.Submit(token)); // A prior submission cannot certify a new recording.
        cache.Poll();
        released.Reset();
        recycled.Reset();
        auto retry = cache.Acquire(device, desc);
        ASSERT_TRUE(retry);
        EXPECT_NE(firstId, retry->GetResourceInstanceId());
        EXPECT_NE(heldId, retry->GetResourceInstanceId());
    }

    TEST(RecordingUploadCacheValidation, FailedCommitStaysQuarantinedWhenFallbackSubmits)
    {
        FakeDevice device;
        RenderSubmissionTracker tracker;
        ASSERT_TRUE(tracker.Initialize(&device));
        RecordingUploadCache cache;
        cache.SetTracker(&tracker);
        RHIBufferDesc desc;
        desc.size = 256;
        desc.memoryType = RHIMemoryType::Upload;
        desc.usage = RHIBufferUsage::Constant;
        desc.debugName = "CommitProbe";
        auto failed = cache.Acquire(device, desc);
        ASSERT_TRUE(failed);
        const auto failedId = failed->GetResourceInstanceId();
        static_cast<FakeBuffer*>(failed.Get())->SetCommitSucceeds(false);
        ASSERT_NE(nullptr, failed->Map());
        EXPECT_FALSE(cache.Commit(*failed));
        failed.Reset();
        device.retainedBuffers.clear();

        auto fallback = cache.Acquire(device, desc);
        ASSERT_TRUE(fallback);
        const auto fallbackId = fallback->GetResourceInstanceId();
        ASSERT_NE(failedId, fallbackId);
        ASSERT_NE(nullptr, fallback->Map());
        ASSERT_TRUE(cache.Commit(*fallback));
        FakeCommandContext context;
        GPUCompletionToken token;
        ASSERT_TRUE(InsertGPUCompletionPoint(token, tracker.Submit(&context)));
        ASSERT_TRUE(cache.Submit(token));
        ASSERT_EQ(GPUCompletionStatus::Completed, tracker.Query(token));
        fallback.Reset();
        device.retainedBuffers.clear();
        cache.Poll();
        auto recycled = cache.Acquire(device, desc);
        ASSERT_TRUE(recycled);
        EXPECT_EQ(fallbackId, recycled->GetResourceInstanceId());
        auto extra = cache.Acquire(device, desc);
        ASSERT_TRUE(extra);
        EXPECT_NE(failedId, extra->GetResourceInstanceId());
        cache.Abort();
    }

    TEST(RecordingUploadCacheValidation, TrackerChangeCannotCompletePendingOrRecordingStorage)
    {
        FakeDevice device;
        device.deferFenceCompletion = true;
        RenderSubmissionTracker first, second;
        ASSERT_TRUE(first.Initialize(&device));
        ASSERT_TRUE(second.Initialize(&device));
        RecordingUploadCache cache;
        cache.SetTracker(&first);
        RHIBufferDesc desc;
        desc.size = 256;
        desc.memoryType = RHIMemoryType::Upload;
        desc.usage = RHIBufferUsage::Constant;
        desc.debugName = "SwitchProbe";
        auto inFlight = cache.Acquire(device, desc);
        ASSERT_TRUE(inFlight);
        FakeCommandContext context;
        GPUCompletionToken token;
        ASSERT_TRUE(InsertGPUCompletionPoint(token, first.Submit(&context)));
        ASSERT_TRUE(cache.Submit(token));
        ASSERT_EQ(GPUCompletionStatus::Pending, first.Query(token));
        auto recording = cache.Acquire(device, desc);
        ASSERT_TRUE(recording);
        auto pendingId = inFlight->GetResourceInstanceId();
        auto recordingId = recording->GetResourceInstanceId();
        inFlight.Reset();
        recording.Reset();
        device.retainedBuffers.clear();
        device.RestartSubmissionValuesForNewTracker();
        device.deferFenceCompletion = false;
        ASSERT_EQ(token.points[0], second.Submit(&context));
        ASSERT_EQ(GPUCompletionStatus::Completed, second.Query(token));
        ASSERT_EQ(GPUCompletionStatus::Pending, first.Query(token));
        cache.SetTracker(&second);
        cache.Poll();
        auto next = cache.Acquire(device, desc);
        ASSERT_TRUE(next);
        EXPECT_NE(pendingId, next->GetResourceInstanceId());
        EXPECT_NE(recordingId, next->GetResourceInstanceId());
        cache.Reset();
    }

    TEST(RecordingUploadCacheValidation, AbortedAndLostRecordingsCannotLeakIntoNewTimeline)
    {
        FakeDevice device;
        RenderSubmissionTracker tracker;
        ASSERT_TRUE(tracker.Initialize(&device));
        RecordingUploadCache cache;
        cache.SetTracker(&tracker);
        RHIBufferDesc desc;
        desc.memoryType = RHIMemoryType::Upload;
        desc.usage = RHIBufferUsage::Constant;
        desc.size = 256;
        desc.debugName = "TimelineProbe";
        auto first = cache.Acquire(device, desc);
        ASSERT_TRUE(first);
        const auto id = first->GetResourceInstanceId();
        cache.Abort();
        first.Reset();
        device.retainedBuffers.clear();
        auto second = cache.Acquire(device, desc);
        ASSERT_TRUE(second);
        EXPECT_NE(id, second->GetResourceInstanceId());
        const auto secondId = second->GetResourceInstanceId();
        FakeCommandContext context;
        const auto point = tracker.Submit(&context);
        GPUCompletionToken token;
        ASSERT_TRUE(InsertGPUCompletionPoint(token, point));
        ASSERT_TRUE(cache.Submit(token));
        second.Reset();
        device.retainedBuffers.clear();
        tracker.MarkDeviceLost();
        cache.Poll();
        RenderSubmissionTracker next;
        ASSERT_TRUE(next.Initialize(&device));
        cache.SetTracker(&next);
        cache.Poll();
        auto current = cache.Acquire(device, desc);
        ASSERT_TRUE(current);
        EXPECT_NE(secondId, current->GetResourceInstanceId());
        cache.Reset();
    }

    TEST(FrameConstantUploadArenaValidation, FrozenPageWaitsForBothCompletionAndReplayRetirement)
    {
        FakeDevice device;
        device.deferFenceCompletion = true;
        RenderSubmissionTracker tracker;
        ASSERT_TRUE(tracker.Initialize(&device));
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 2, "FrozenReplay"));
        arena.SetSubmissionTracker(&tracker);
        const uint32 values[] = {11, 22, 33};
        FrameConstantUploadAllocation first, peer, other, next;
        ASSERT_TRUE(arena.Allocate(values, sizeof(uint32), first));
        auto cache = arena.PinRecordedPage(first.buffer.Get());
        ASSERT_TRUE(cache);
        auto graph = arena.PinRecordedPage(first.buffer.Get());
        ASSERT_EQ(cache, graph);
        EXPECT_FALSE(arena.IsRecordedPageReusable(first.buffer.Get(), cache));
        ASSERT_TRUE(arena.Allocate(values + 1, sizeof(uint32), peer));
        EXPECT_EQ(first.pageIdentity, peer.pageIdentity);
        EXPECT_EQ(1u, peer.slot);
        ASSERT_TRUE(arena.Allocate(values + 2, sizeof(uint32), other));
        ASSERT_NE(first.pageIdentity, other.pageIdentity);
        auto earlyRelease = arena.PinRecordedPage(other.buffer.Get());
        ASSERT_TRUE(earlyRelease);
        const auto original = static_cast<FakeBuffer*>(first.buffer.Get())->GetStorage();

        FakeCommandContext context;
        const auto point = tracker.Submit(&context);
        GPUCompletionToken token;
        ASSERT_TRUE(InsertGPUCompletionPoint(token, point));
        ASSERT_TRUE(arena.NotifySubmission(token));
        EXPECT_FALSE(arena.PinRecordedPage(first.buffer.Get()));
        ASSERT_EQ(GPUCompletionStatus::Pending, tracker.Query(token));
        EXPECT_TRUE(arena.IsRecordedPageReusable(first.buffer.Get(), cache));
        EXPECT_FALSE(arena.IsRecordedPageReusable(first.buffer.Get(), {}));
        EXPECT_FALSE(arena.IsRecordedPageReusable(nullptr, graph));
        EXPECT_FALSE(arena.IsRecordedPageReusable(other.buffer.Get(), graph));
        EXPECT_FALSE(arena.IsRecordedPageReusable(first.buffer.Get(), earlyRelease));
        {
            FrameConstantUploadArena foreign;
            ASSERT_TRUE(foreign.Initialize(&device, 256, 1, "ForeignArena"));
            foreign.SetSubmissionTracker(&tracker);
            EXPECT_FALSE(foreign.IsRecordedPageReusable(first.buffer.Get(), graph));
            const std::shared_ptr<const void> wrongOwner(earlyRelease, graph.get());
            const std::shared_ptr<const void> wrongAddress(graph, earlyRelease.get());
            EXPECT_FALSE(arena.IsRecordedPageReusable(first.buffer.Get(), wrongOwner));
            EXPECT_FALSE(arena.IsRecordedPageReusable(first.buffer.Get(), wrongAddress));
        }
        earlyRelease.reset();
        cache.reset();
        ASSERT_TRUE(arena.Allocate(values, sizeof(uint32), next));
        EXPECT_NE(first.pageIdentity, next.pageIdentity);
        EXPECT_NE(other.pageIdentity, next.pageIdentity);
        arena.ReleaseUnsubmittedFrame();
        ASSERT_FALSE(device.retainedFences.empty());
        device.retainedFences.front()->Signal(point.value);
        arena.PollCompletions();
        EXPECT_FALSE(arena.PinRecordedPage(first.buffer.Get()));
        EXPECT_TRUE(arena.IsRecordedPageReusable(first.buffer.Get(), graph));
        ASSERT_TRUE(arena.Allocate(values, sizeof(uint32), next));
        EXPECT_EQ(other.pageIdentity, next.pageIdentity);
        EXPECT_EQ(original, static_cast<FakeBuffer*>(first.buffer.Get())->GetStorage());
        arena.ReleaseUnsubmittedFrame();
        graph.reset();
        ASSERT_TRUE(arena.Allocate(values + 2, sizeof(uint32), next));
        EXPECT_EQ(first.pageIdentity, next.pageIdentity);
        EXPECT_EQ(0u, next.slot);
    }

    TEST(FrameConstantUploadArenaValidation, FrozenAbortRequiresLeaseReleaseAndExactRecordingOwner)
    {
        FakeDevice device;
        RenderSubmissionTracker tracker;
        ASSERT_TRUE(tracker.Initialize(&device));
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 2, "FrozenAbort"));
        const uint32 value = 17;
        FrameConstantUploadAllocation untracked, first, other;
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), untracked));
        EXPECT_FALSE(arena.PinRecordedPage(untracked.buffer.Get()));
        arena.ReleaseUnsubmittedFrame();
        arena.SetSubmissionTracker(&tracker);
        EXPECT_FALSE(arena.PinRecordedPage(nullptr));
        EXPECT_FALSE(arena.PinRecordedPage(untracked.buffer.Get()));
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), first));
        auto pin = arena.PinRecordedPage(first.buffer.Get());
        ASSERT_TRUE(pin);
        arena.ReleaseUnsubmittedFrame();
        EXPECT_FALSE(arena.PinRecordedPage(first.buffer.Get()));
        EXPECT_FALSE(arena.IsRecordedPageReusable(first.buffer.Get(), pin));
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), other));
        EXPECT_NE(first.pageIdentity, other.pageIdentity);
        FakeCommandContext context;
        GPUCompletionToken unrelated;
        ASSERT_TRUE(InsertGPUCompletionPoint(unrelated, tracker.Submit(&context)));
        ASSERT_TRUE(arena.NotifySubmission(unrelated));
        arena.PollCompletions();
        EXPECT_FALSE(arena.IsRecordedPageReusable(first.buffer.Get(), pin));
        pin.reset();
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), other));
        EXPECT_EQ(first.pageIdentity, other.pageIdentity);
        EXPECT_EQ(0u, other.slot);
    }

    TEST(FrameConstantUploadArenaValidation, FrozenPagesRejectStaleEvidenceTrackerSwitchAndLoss)
    {
        FakeDevice device;
        RenderSubmissionTracker first, second;
        ASSERT_TRUE(first.Initialize(&device));
        ASSERT_TRUE(second.Initialize(&device));
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 1, "FrozenTimeline"));
        arena.SetSubmissionTracker(&first);
        FakeCommandContext context;
        GPUCompletionToken stale;
        ASSERT_TRUE(InsertGPUCompletionPoint(stale, first.Submit(&context)));
        const uint32 value = 42;
        FrameConstantUploadAllocation a, b, c;
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), a));
        auto pin = arena.PinRecordedPage(a.buffer.Get());
        ASSERT_TRUE(pin);
        EXPECT_FALSE(arena.NotifySubmission(stale));
        EXPECT_FALSE(arena.IsRecordedPageReusable(a.buffer.Get(), pin));
        pin.reset();
        EXPECT_FALSE(arena.PinRecordedPage(a.buffer.Get()));
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), b));
        EXPECT_NE(a.pageIdentity, b.pageIdentity);
        pin = arena.PinRecordedPage(b.buffer.Get());
        ASSERT_TRUE(pin);
        arena.ReleaseUnsubmittedFrame();
        arena.SetSubmissionTracker(&second);
        pin.reset();
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), c));
        EXPECT_NE(b.pageIdentity, c.pageIdentity);
        pin = arena.PinRecordedPage(c.buffer.Get());
        ASSERT_TRUE(pin);
        GPUCompletionToken submitted;
        ASSERT_TRUE(InsertGPUCompletionPoint(submitted, second.Submit(&context)));
        ASSERT_TRUE(arena.NotifySubmission(submitted));
        EXPECT_TRUE(arena.IsRecordedPageReusable(c.buffer.Get(), pin));
        second.MarkDeviceLost();
        EXPECT_FALSE(arena.IsRecordedPageReusable(c.buffer.Get(), pin));
        arena.PollCompletions();
        pin.reset();
        EXPECT_EQ(3u, arena.GetUnusablePageCount());
        EXPECT_FALSE(arena.PinRecordedPage(c.buffer.Get()));
    }

    TEST(FrameConstantUploadArenaValidation, CompletedFrozenPageRejectsRepeatedReplayEvidence)
    {
        FakeDevice device;
        RenderSubmissionTracker tracker;
        ASSERT_TRUE(tracker.Initialize(&device));
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 1, "FrozenReplayEvidence"));
        arena.SetSubmissionTracker(&tracker);
        const uint32 value = 42;
        FrameConstantUploadAllocation first, next;
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), first));
        auto pin = arena.PinRecordedPage(first.buffer.Get());
        ASSERT_TRUE(pin);
        FakeCommandContext context;
        GPUCompletionToken original, replay;
        ASSERT_TRUE(InsertGPUCompletionPoint(original, tracker.Submit(&context)));
        ASSERT_TRUE(arena.NotifySubmission(original));
        arena.PollCompletions();
        EXPECT_TRUE(arena.IsRecordedPageReusable(first.buffer.Get(), pin));
        ASSERT_TRUE(InsertGPUCompletionPoint(replay, tracker.Submit(&context)));
        ASSERT_TRUE(arena.NotifySubmission(replay));
        EXPECT_TRUE(arena.IsRecordedPageReusable(first.buffer.Get(), pin));
        EXPECT_FALSE(arena.NotifySubmission(replay));
        EXPECT_FALSE(arena.IsRecordedPageReusable(first.buffer.Get(), pin));
        pin.reset();
        EXPECT_EQ(1u, arena.GetUnusablePageCount());
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), next));
        EXPECT_NE(first.pageIdentity, next.pageIdentity);
    }

    TEST(FrameConstantUploadArenaValidation, FrozenReplayRequiresHealthyOriginalTimeline)
    {
        FakeDevice device;
        RenderSubmissionTracker first, second;
        ASSERT_TRUE(first.Initialize(&device));
        ASSERT_TRUE(second.Initialize(&device));
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 1, "FrozenReplayTimeline"));
        arena.SetSubmissionTracker(&first);
        const uint32 value = 42;
        FrameConstantUploadAllocation page;
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), page));
        auto pin = arena.PinRecordedPage(page.buffer.Get());
        ASSERT_TRUE(pin);
        FakeCommandContext context;
        GPUCompletionToken token;
        ASSERT_TRUE(InsertGPUCompletionPoint(token, first.Submit(&context)));
        ASSERT_TRUE(arena.NotifySubmission(token));
        arena.PollCompletions();
        ASSERT_TRUE(arena.IsRecordedPageReusable(page.buffer.Get(), pin));
        device.RestartSubmissionValuesForNewTracker();
        ASSERT_EQ(token.points[0], second.Submit(&context));
        arena.SetSubmissionTracker(&second);
        EXPECT_FALSE(arena.IsRecordedPageReusable(page.buffer.Get(), pin));
        arena.SetSubmissionTracker(&first);
        EXPECT_FALSE(arena.IsRecordedPageReusable(page.buffer.Get(), pin));
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), page));
        pin = arena.PinRecordedPage(page.buffer.Get());
        ASSERT_TRUE(pin);
        GPUCompletionToken current;
        ASSERT_TRUE(InsertGPUCompletionPoint(current, first.Submit(&context)));
        ASSERT_TRUE(arena.NotifySubmission(current));
        ASSERT_TRUE(arena.IsRecordedPageReusable(page.buffer.Get(), pin));
        device.runtimeStatus = RHIDeviceRuntimeStatus::DeviceLost;
        EXPECT_FALSE(arena.IsRecordedPageReusable(page.buffer.Get(), pin));
    }

    TEST(FrameConstantUploadArenaValidation, BatchSubmissionProtectsEveryPageUntilExplicitPoll)
    {
        FakeDevice device;
        device.deferFenceCompletion = true;
        RenderSubmissionTracker tracker;
        ASSERT_TRUE(tracker.Initialize(&device));
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 3, "BatchSubmission"));
        arena.SetSubmissionTracker(&tracker);
        const uint32 values[] = {1, 2, 3, 4};
        std::vector<FrameConstantUploadAllocation> submitted;
        ASSERT_TRUE(arena.AllocateBatch(values, sizeof(uint32), 4, submitted));
        ASSERT_EQ(4u, submitted.size());
        ASSERT_NE(submitted.front().pageIdentity, submitted.back().pageIdentity);
        FakeCommandContext context;
        const GPUCompletionPoint point = tracker.Submit(&context);
        GPUCompletionToken token;
        ASSERT_TRUE(InsertGPUCompletionPoint(token, point));
        ASSERT_TRUE(arena.NotifySubmission(token));
        std::vector<FrameConstantUploadAllocation> next;
        ASSERT_TRUE(arena.AllocateBatch(values, sizeof(uint32), 2, next));
        EXPECT_NE(submitted.front().pageIdentity, next.front().pageIdentity);
        EXPECT_NE(submitted.back().pageIdentity, next.front().pageIdentity);
        ASSERT_FALSE(device.retainedFences.empty());
        static_cast<FakeFence*>(device.retainedFences.front().Get())->Signal(point.value);
        arena.PollCompletions();
        ASSERT_TRUE(arena.AllocateBatch(values, sizeof(uint32), 4, next));
        ASSERT_EQ(submitted.size(), next.size());
        for (size_t i = 0; i < next.size(); ++i)
        {
            EXPECT_EQ(submitted[i].pageIdentity, next[i].pageIdentity);
            EXPECT_EQ(submitted[i].slot, next[i].slot);
        }
        EXPECT_EQ(3u, arena.GetPageCount());
    }

    TEST(FrameConstantUploadArenaValidation, TrackerSwitchRejectsEqualValuesFromIndependentTimelines)
    {
        FakeDevice device;
        RenderSubmissionTracker firstTracker;
        RenderSubmissionTracker secondTracker;
        ASSERT_TRUE(firstTracker.Initialize(&device));
        ASSERT_TRUE(secondTracker.Initialize(&device));
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 1, "TimelineCollision"));
        arena.SetSubmissionTracker(&firstTracker);
        const uint32 firstValue = 0x12345678U;
        FrameConstantUploadAllocation first;
        ASSERT_TRUE(arena.Allocate(&firstValue, sizeof(firstValue), first));
        auto* firstBuffer = static_cast<FakeBuffer*>(first.buffer.Get());
        const auto original = firstBuffer->GetStorage();
        device.deferFenceCompletion = true;
        FakeCommandContext context;
        const auto a = firstTracker.Submit(&context);
        ASSERT_EQ(a.domain, GPUQueueDomain::Graphics);
        ASSERT_EQ(a.value, 1U);
        GPUCompletionToken token;
        ASSERT_TRUE(InsertGPUCompletionPoint(token, a));
        ASSERT_TRUE(arena.NotifySubmission(token));
        ASSERT_EQ(firstTracker.Query(token), GPUCompletionStatus::Pending);

        arena.SetSubmissionTracker(&secondTracker);
        device.RestartSubmissionValuesForNewTracker();
        device.deferFenceCompletion = false;
        const auto b = secondTracker.Submit(&context);
        ASSERT_EQ(b.domain, a.domain);
        ASSERT_EQ(b.value, a.value);
        ASSERT_EQ(secondTracker.Query(token), GPUCompletionStatus::Completed);
        arena.PollCompletions();
        EXPECT_EQ(arena.GetUnusablePageCount(), 1U);
        const uint32 nextValue = 0x87654321U;
        FrameConstantUploadAllocation next;
        ASSERT_TRUE(arena.Allocate(&nextValue, sizeof(nextValue), next));
        EXPECT_NE(next.pageIdentity, first.pageIdentity);
        EXPECT_NE(next.buffer.Get(), first.buffer.Get());
        EXPECT_EQ(firstBuffer->GetStorage(), original);
        EXPECT_EQ(firstTracker.Query(token), GPUCompletionStatus::Pending);
        EXPECT_EQ(device.waitIdleCount, 0U);

        arena.ReleaseUnsubmittedFrame();
        ASSERT_FALSE(device.retainedFences.empty());
        device.retainedFences.front()->Signal(a.value);
        ASSERT_EQ(firstTracker.Query(token), GPUCompletionStatus::Completed);
        arena.Shutdown();
        EXPECT_EQ(arena.GetPageCount(), 0U);
        ASSERT_TRUE(arena.Initialize(&device, 256, 1, "NewArena"));
        EXPECT_EQ(arena.GetUnusablePageCount(), 0U);
        arena.SetSubmissionTracker(&secondTracker);
        FrameConstantUploadAllocation fresh;
        ASSERT_TRUE(arena.Allocate(&nextValue, sizeof(nextValue), fresh));
        EXPECT_NE(fresh.buffer.Get(), first.buffer.Get());
    }

    TEST(FrameConstantUploadArenaValidation, TrackerSwitchIsolatesOpenPagesButPreservesExplicitAborts)
    {
        FakeDevice device;
        RenderSubmissionTracker firstTracker;
        RenderSubmissionTracker secondTracker;
        ASSERT_TRUE(firstTracker.Initialize(&device));
        ASSERT_TRUE(secondTracker.Initialize(&device));
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 2, "OpenTimelineChange"));
        arena.SetSubmissionTracker(&firstTracker);
        const uint32 values[] = {1U, 2U, 3U};
        std::vector<FrameConstantUploadAllocation> recorded;
        ASSERT_TRUE(arena.AllocateBatch(values, sizeof(uint32), 3, recorded));
        ASSERT_EQ(arena.GetPageCount(), 2U);
        arena.SetSubmissionTracker(nullptr);
        arena.SetSubmissionTracker(&secondTracker);
        EXPECT_EQ(arena.GetUnusablePageCount(), 2U);
        FrameConstantUploadAllocation next;
        ASSERT_TRUE(arena.Allocate(values, sizeof(uint32), next));
        EXPECT_NE(next.pageIdentity, recorded.front().pageIdentity);
        EXPECT_NE(next.pageIdentity, recorded.back().pageIdentity);
        EXPECT_EQ(next.slot, 0U);
        arena.ReleaseUnsubmittedFrame();
        arena.SetSubmissionTracker(&firstTracker);
        FrameConstantUploadAllocation reused;
        ASSERT_TRUE(arena.Allocate(values, sizeof(uint32), reused));
        EXPECT_EQ(reused.pageIdentity, next.pageIdentity);
        EXPECT_EQ(reused.slot, 0U);
        EXPECT_EQ(arena.GetUnusablePageCount(), 2U);
    }

    TEST(FrameConstantUploadArenaValidation, SameTrackerRebindPreservesRecordingAndCompletion)
    {
        FakeDevice device;
        device.deferFenceCompletion = true;
        RenderSubmissionTracker tracker;
        ASSERT_TRUE(tracker.Initialize(&device));
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 2, "SameTimeline"));
        arena.SetSubmissionTracker(&tracker);
        const uint32 value = 42U;
        FrameConstantUploadAllocation first, peer;
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), first));
        arena.SetSubmissionTracker(&tracker);
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), peer));
        EXPECT_EQ(first.pageIdentity, peer.pageIdentity);
        EXPECT_EQ(peer.slot, 1U);
        FakeCommandContext context;
        const auto point = tracker.Submit(&context);
        GPUCompletionToken completion;
        ASSERT_TRUE(InsertGPUCompletionPoint(completion, point));
        ASSERT_TRUE(arena.NotifySubmission(completion));
        arena.SetSubmissionTracker(&tracker);
        arena.PollCompletions();
        EXPECT_EQ(arena.GetUnusablePageCount(), 0U);
        ASSERT_EQ(tracker.Query(completion), GPUCompletionStatus::Pending);
        device.retainedFences.front()->Signal(point.value);
        arena.PollCompletions();
        arena.SetSubmissionTracker(nullptr);
        tracker.Shutdown();
        ASSERT_TRUE(tracker.Initialize(&device));
        arena.SetSubmissionTracker(&tracker);
        FrameConstantUploadAllocation completed;
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), completed));
        EXPECT_EQ(completed.pageIdentity, first.pageIdentity);
        EXPECT_EQ(completed.slot, 0U);
        EXPECT_EQ(arena.GetUnusablePageCount(), 0U);
        EXPECT_EQ(device.waitIdleCount, 0U);
    }

    TEST(FrameConstantUploadArenaValidation, BatchRejectsInvalidInputBeforeMapping)
    {
        FakeDevice device;
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 3, "BatchInvalid"));
        std::vector<FrameConstantUploadAllocation> batch;
        const uint32 value = 7;
        const auto reject = [&](const void* source, uint64 size, uint32 count)
        {
            batch.resize(1);
            EXPECT_FALSE(arena.AllocateBatch(source, size, count, batch));
            EXPECT_TRUE(batch.empty());
            EXPECT_EQ(0u, arena.GetPageCount());
        };
        reject(nullptr, sizeof(value), 1);
        reject(&value, 0, 1);
        reject(&value, sizeof(value), 0);
        reject(&value, 257, 1);
        reject(&value, std::numeric_limits<uint64>::max(), 2);
        device.runtimeStatus = RHIDeviceRuntimeStatus::DeviceLost;
        reject(&value, sizeof(value), 1);
        device.runtimeStatus = RHIDeviceRuntimeStatus::Ready;
        ASSERT_TRUE(arena.Initialize(&device, UINT32_MAX, 1, "BatchAddressOverflow"));
        reject(&value, UINT32_MAX, UINT32_MAX);
        EXPECT_EQ(0u, device.createdBufferCount);
    }

    TEST(FrameConstantUploadArenaValidation, BackendExceptionCannotPublishAPartialBatch)
    {
        FakeDevice device;
        device.throwOnBufferCreation = 2;
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 2, "ThrowingBatch"));
        const uint32 records[] = {11, 22, 33};
        std::vector<FrameConstantUploadAllocation> bindings(1);
        EXPECT_FALSE(arena.AllocateBatch(records, sizeof(uint32), 3, bindings));
        EXPECT_TRUE(bindings.empty());
        ASSERT_EQ(arena.GetPageCount(), 1u);
        auto* first = device.lastCreatedBuffer;
        ASSERT_NE(first, nullptr);
        ASSERT_TRUE(arena.AllocateBatch(records, sizeof(uint32), 1, bindings));
        EXPECT_NE(bindings.front().buffer.Get(), first);
        EXPECT_EQ(0, std::memcmp(first->GetStorage().data() + 256, records + 1, sizeof(uint32)));
        arena.ReleaseUnsubmittedFrame();
        ASSERT_TRUE(arena.AllocateBatch(records, sizeof(uint32), 2, bindings));
        EXPECT_EQ(bindings.front().buffer.Get(), first);
    }

    TEST(FrameConstantUploadArenaValidation, FailedSecondPageReturnsNoBatchAndPreservesEarlierSlots)
    {
        for (bool failMap : {true, false})
        {
            FakeDevice device;
            FrameConstantUploadArena arena;
            ASSERT_TRUE(arena.Initialize(&device, 256, 3, "BatchFailedPage"));
            const uint32 marker = 0x12345678;
            FrameConstantUploadAllocation prefix;
            ASSERT_TRUE(arena.Allocate(&marker, sizeof(marker), prefix));
            device.bufferMapSucceeds = !failMap;
            device.bufferCommitSucceeds = failMap;
            const uint32 values[] = {4, 5, 6, 7};
            std::vector<FrameConstantUploadAllocation> batch(1);
            EXPECT_FALSE(arena.AllocateBatch(values, sizeof(uint32), 4, batch));
            EXPECT_TRUE(batch.empty());
            ASSERT_EQ(2u, arena.GetPageCount());
            EXPECT_EQ(1u, arena.GetUnusablePageCount());
            const auto* first = static_cast<const FakeBuffer*>(prefix.buffer.Get());
            EXPECT_EQ(0, std::memcmp(first->GetStorage().data(), &marker, sizeof(marker)));
            EXPECT_EQ(2u, first->GetCommitMappedWriteCount());
            auto* failed = device.lastCreatedBuffer;
            EXPECT_EQ(1u, failed->GetMapCount());
            EXPECT_EQ(failMap ? 0u : 1u, failed->GetCommitMappedWriteCount());
            device.bufferMapSucceeds = true;
            device.bufferCommitSucceeds = true;
            ASSERT_TRUE(arena.AllocateBatch(values, sizeof(uint32), 2, batch));
            EXPECT_NE(first, batch.front().buffer.Get());
            EXPECT_NE(failed, batch.front().buffer.Get());
            arena.ReleaseUnsubmittedFrame();
            ASSERT_TRUE(arena.AllocateBatch(values, sizeof(uint32), 4, batch));
            EXPECT_EQ(first, batch.front().buffer.Get());
            EXPECT_NE(failed, batch.back().buffer.Get());
        }
    }

    TEST(FrameConstantUploadArenaValidation,
         RecordingPageSkipsFenceQueriesUntilRolloverOrExplicitPoll)
    {
        FakeDevice device;
        device.deferFenceCompletion = true;
        RenderSubmissionTracker tracker;
        ASSERT_TRUE(tracker.Initialize(&device));
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 4, "RecordingPageReuse"));
        arena.SetSubmissionTracker(&tracker);
        const uint32 value = 42;
        FrameConstantUploadAllocation submitted;
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), submitted));
        FakeCommandContext context;
        const GPUCompletionPoint point = tracker.Submit(&context);
        GPUCompletionToken token;
        ASSERT_TRUE(InsertGPUCompletionPoint(token, point));
        ASSERT_TRUE(arena.NotifySubmission(token));
        ASSERT_FALSE(device.retainedFences.empty());
        auto* fence = static_cast<FakeFence*>(device.retainedFences.front().Get());
        const uint64 before = fence->GetQueryCount();
        FrameConstantUploadAllocation current;
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), current));
        EXPECT_NE(submitted.pageIdentity, current.pageIdentity);
        ASSERT_EQ(before + 1, fence->GetQueryCount());
        FrameConstantUploadAllocation next;
        for (uint32 slot = 1; slot < 4; ++slot)
        {
            ASSERT_TRUE(arena.Allocate(&value, sizeof(value), next));
            EXPECT_EQ(current.pageIdentity, next.pageIdentity);
            EXPECT_EQ(slot, next.slot);
        }
        EXPECT_EQ(before + 1, fence->GetQueryCount());
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), next));
        EXPECT_EQ(before + 2, fence->GetQueryCount());
        EXPECT_NE(current.pageIdentity, next.pageIdentity);
        EXPECT_NE(submitted.pageIdentity, next.pageIdentity);
        EXPECT_EQ(0u, next.slot);
        fence->Signal(point.value);
        arena.PollCompletions();
        EXPECT_EQ(before + 3, fence->GetQueryCount());
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), next));
        EXPECT_EQ(submitted.pageIdentity, next.pageIdentity);
        EXPECT_EQ(0u, next.slot);
        arena.ReleaseUnsubmittedFrame();
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), next));
        EXPECT_EQ(submitted.pageIdentity, next.pageIdentity);
        EXPECT_EQ(0u, next.slot);
        EXPECT_EQ(before + 3, fence->GetQueryCount());
    }

    TEST(FrameConstantUploadArenaValidation, ConcurrentWritesPublishDistinctSlotsAcrossPageGrowth)
    {
        FakeDevice device;
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 4, "ConcurrentRecording"));
        std::array<FrameConstantUploadAllocation, 64> allocations{};
        const auto write = [&](uint32 start)
        {
            for (uint32 index = start; index < allocations.size(); index += 2)
            {
                ASSERT_TRUE(arena.Allocate(&index, sizeof(index), allocations[index]));
            }
        };
        std::thread writer(write, 1u);
        write(0u);
        writer.join();
        EXPECT_EQ(16u, arena.GetPageCount());
        for (uint32 index = 0; index < allocations.size(); ++index)
        {
            const auto& allocation = allocations[index];
            ASSERT_TRUE(allocation.IsValid());
            const auto* buffer = static_cast<const FakeBuffer*>(allocation.buffer.Get());
            uint32 actual = 0;
            std::memcpy(&actual, buffer->GetStorage().data() + allocation.dynamicOffset, sizeof(actual));
            EXPECT_EQ(index, actual);
        }
    }

    TEST(FrameConstantUploadArenaValidation,
         CompletionTrackedPagesRejectUnissuedAndStaleTokensAndReuseOnlyAfterCompletion)
    {
        FakeDevice device;
        device.deferFenceCompletion = true;
        RenderSubmissionTracker tracker;
        ASSERT_TRUE(tracker.Initialize(&device));

        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 2, "FrameConstantArenaCompletion"));
        arena.SetSubmissionTracker(&tracker);
        const uint32 value = 1;
        FrameConstantUploadAllocation first;
        FrameConstantUploadAllocation firstPeer;
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), first));
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), firstPeer));
        EXPECT_EQ(first.pageIdentity, firstPeer.pageIdentity);
        EXPECT_NE(first.dynamicOffset, firstPeer.dynamicOffset);

        FakeCommandContext submittedContext;
        const GPUCompletionPoint firstSubmission = tracker.Submit(&submittedContext);
        ASSERT_EQ(GPUQueueDomain::Graphics, firstSubmission.domain);
        ASSERT_NE(0u, firstSubmission.value);
        GPUCompletionToken completion;
        ASSERT_TRUE(InsertGPUCompletionPoint(completion, firstSubmission));
        ASSERT_TRUE(arena.NotifySubmission(completion));

        FrameConstantUploadAllocation pending;
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), pending));
        EXPECT_NE(first.pageIdentity, pending.pageIdentity)
            << "pending completion must not reuse the submitted page";

        ASSERT_FALSE(device.retainedFences.empty());
        static_cast<FakeFence*>(device.retainedFences.front().Get())->Signal(
            firstSubmission.value);
        arena.PollCompletions();
        FrameConstantUploadAllocation completed;
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), completed));
        EXPECT_EQ(first.pageIdentity, completed.pageIdentity);
        EXPECT_EQ(0u, completed.dynamicOffset);

        FrameConstantUploadArena rollbackArena;
        ASSERT_TRUE(rollbackArena.Initialize(&device, 256, 2, "FrameConstantArenaRollback"));
        rollbackArena.SetSubmissionTracker(&tracker);
        FrameConstantUploadAllocation rejected;
        FrameConstantUploadAllocation rejectedPeer;
        ASSERT_TRUE(rollbackArena.Allocate(&value, sizeof(value), rejected));
        ASSERT_TRUE(rollbackArena.Allocate(&value, sizeof(value), rejectedPeer));
        EXPECT_EQ(rejected.pageIdentity, rejectedPeer.pageIdentity);
        rollbackArena.ReleaseUnsubmittedFrame();
        FrameConstantUploadAllocation retry;
        ASSERT_TRUE(rollbackArena.Allocate(&value, sizeof(value), retry));
        EXPECT_EQ(rejected.pageIdentity, retry.pageIdentity);
        EXPECT_EQ(0u, retry.dynamicOffset);

        FrameConstantUploadArena missingTrackerArena;
        ASSERT_TRUE(missingTrackerArena.Initialize(
            &device, 256, 2, "FrameConstantArenaMissingTracker"));
        FrameConstantUploadAllocation missingTracker;
        ASSERT_TRUE(missingTrackerArena.Allocate(
            &value, sizeof(value), missingTracker));
        EXPECT_FALSE(missingTrackerArena.NotifySubmission(completion));
        EXPECT_EQ(1u, missingTrackerArena.GetUnusablePageCount());

        FrameConstantUploadArena unissuedArena;
        ASSERT_TRUE(unissuedArena.Initialize(&device, 256, 2, "FrameConstantArenaUnissued"));
        unissuedArena.SetSubmissionTracker(&tracker);
        FrameConstantUploadAllocation unissued;
        ASSERT_TRUE(unissuedArena.Allocate(&value, sizeof(value), unissued));
        GPUCompletionToken unissuedCompletion;
        ASSERT_TRUE(InsertGPUCompletionPoint(
            unissuedCompletion,
            {GPUQueueDomain::Graphics, firstSubmission.value + 1u}));
        EXPECT_FALSE(unissuedArena.NotifySubmission(unissuedCompletion));
        EXPECT_EQ(1u, unissuedArena.GetUnusablePageCount());
        FrameConstantUploadAllocation afterInvalid;
        ASSERT_TRUE(unissuedArena.Allocate(&value, sizeof(value), afterInvalid));
        EXPECT_NE(unissued.pageIdentity, afterInvalid.pageIdentity);

        const GPUCompletionPoint secondSubmission = tracker.Submit(&submittedContext);
        ASSERT_EQ(GPUQueueDomain::Graphics, secondSubmission.domain);
        ASSERT_GT(secondSubmission.value, firstSubmission.value);
        FrameConstantUploadArena staleArena;
        ASSERT_TRUE(staleArena.Initialize(&device, 256, 2, "FrameConstantArenaStale"));
        staleArena.SetSubmissionTracker(&tracker);
        FrameConstantUploadAllocation stale;
        ASSERT_TRUE(staleArena.Allocate(&value, sizeof(value), stale));
        EXPECT_FALSE(staleArena.NotifySubmission(completion));
        EXPECT_EQ(1u, staleArena.GetUnusablePageCount());
        FrameConstantUploadAllocation afterStale;
        ASSERT_TRUE(staleArena.Allocate(&value, sizeof(value), afterStale));
        EXPECT_NE(stale.pageIdentity, afterStale.pageIdentity);

        FakeCommandContext computeContext(RHICommandQueueType::Compute);
        const GPUCompletionPoint computeSubmission = tracker.Submit(&computeContext);
        ASSERT_EQ(GPUQueueDomain::Compute, computeSubmission.domain);
        ASSERT_NE(0u, computeSubmission.value);
        FrameConstantUploadArena extraDomainArena;
        ASSERT_TRUE(extraDomainArena.Initialize(
            &device, 256, 2, "FrameConstantArenaExtraDomain"));
        extraDomainArena.SetSubmissionTracker(&tracker);
        FrameConstantUploadAllocation extraDomain;
        ASSERT_TRUE(extraDomainArena.Allocate(&value, sizeof(value), extraDomain));
        GPUCompletionToken extraDomainCompletion;
        ASSERT_TRUE(InsertGPUCompletionPoint(
            extraDomainCompletion, secondSubmission));
        ASSERT_TRUE(InsertGPUCompletionPoint(
            extraDomainCompletion, computeSubmission));
        EXPECT_FALSE(extraDomainArena.NotifySubmission(extraDomainCompletion));
        EXPECT_EQ(1u, extraDomainArena.GetUnusablePageCount());

        FakeDevice lostBeforeNotifyDevice;
        lostBeforeNotifyDevice.deferFenceCompletion = true;
        RenderSubmissionTracker lostBeforeNotifyTracker;
        ASSERT_TRUE(lostBeforeNotifyTracker.Initialize(&lostBeforeNotifyDevice));
        const GPUCompletionPoint lostBeforeNotifySubmission =
            lostBeforeNotifyTracker.Submit(&submittedContext);
        ASSERT_EQ(GPUQueueDomain::Graphics, lostBeforeNotifySubmission.domain);
        ASSERT_NE(0u, lostBeforeNotifySubmission.value);
        FrameConstantUploadArena lostBeforeNotifyArena;
        ASSERT_TRUE(lostBeforeNotifyArena.Initialize(
            &lostBeforeNotifyDevice, 256, 2, "FrameConstantArenaLostBeforeNotify"));
        lostBeforeNotifyArena.SetSubmissionTracker(&lostBeforeNotifyTracker);
        FrameConstantUploadAllocation lostBeforeNotify;
        ASSERT_TRUE(lostBeforeNotifyArena.Allocate(
            &value, sizeof(value), lostBeforeNotify));
        GPUCompletionToken lostBeforeNotifyCompletion;
        ASSERT_TRUE(InsertGPUCompletionPoint(
            lostBeforeNotifyCompletion, lostBeforeNotifySubmission));
        lostBeforeNotifyTracker.MarkDeviceLost();
        EXPECT_FALSE(lostBeforeNotifyArena.NotifySubmission(
            lostBeforeNotifyCompletion));
        EXPECT_EQ(1u, lostBeforeNotifyArena.GetUnusablePageCount());

        FrameConstantUploadArena lostArena;
        ASSERT_TRUE(lostArena.Initialize(&device, 256, 2, "FrameConstantArenaLost"));
        lostArena.SetSubmissionTracker(&tracker);
        FrameConstantUploadAllocation lost;
        ASSERT_TRUE(lostArena.Allocate(&value, sizeof(value), lost));
        GPUCompletionToken currentCompletion;
        ASSERT_TRUE(InsertGPUCompletionPoint(currentCompletion, secondSubmission));
        ASSERT_TRUE(lostArena.NotifySubmission(currentCompletion));
        tracker.MarkDeviceLost();
        lostArena.PollCompletions();
        FrameConstantUploadAllocation afterLost;
        ASSERT_TRUE(lostArena.Allocate(&value, sizeof(value), afterLost));
        EXPECT_NE(lost.pageIdentity, afterLost.pageIdentity);
        EXPECT_EQ(1u, lostArena.GetUnusablePageCount());
    }

    TEST(FrameConstantUploadArenaValidation,
         CompatibilityWaitIdleCompletionEvidenceRemainsUsable)
    {
        FakeDevice device;
        device.backendType = RHIBackendType::DX11;
        device.capabilities.backendType = RHIBackendType::DX11;
        device.capabilities.supportsAsyncCompute = false;
        device.capabilities.emulatesQueueFences = true;
        device.capabilities.queueTopology.completionMode =
            RHIQueueCompletionMode::CompatibilityWaitIdle;
        device.capabilities.queueTopology.logicalQueueDomains = {
            GPUQueueDomain::Graphics,
            GPUQueueDomain::Graphics,
            GPUQueueDomain::Graphics};
        device.capabilities.queueTopology.activeDomainCount = 1;

        RenderSubmissionTracker tracker;
        ASSERT_TRUE(tracker.Initialize(&device));
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(
            &device, 256, 2, "FrameConstantArenaCompatibility"));
        arena.SetSubmissionTracker(&tracker);
        const uint32 value = 1;
        FrameConstantUploadAllocation first;
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), first));

        FakeCommandContext submittedContext;
        const GPUCompletionPoint submission = tracker.Submit(&submittedContext);
        ASSERT_EQ(GPUQueueDomain::Graphics, submission.domain);
        ASSERT_NE(0u, submission.value);
        GPUCompletionToken completion;
        ASSERT_TRUE(InsertGPUCompletionPoint(completion, submission));
        ASSERT_EQ(GPUCompletionStatus::CompatibilityWaitIdle,
                  tracker.Wait(completion));
        ASSERT_TRUE(arena.NotifySubmission(completion));
        arena.PollCompletions();

        FrameConstantUploadAllocation reused;
        ASSERT_TRUE(arena.Allocate(&value, sizeof(value), reused));
        EXPECT_EQ(first.pageIdentity, reused.pageIdentity);
        EXPECT_EQ(0u, reused.dynamicOffset);
    }

    TEST(FrameConstantUploadArenaValidation, BufferAndMapFailuresAreFailClosed)
    {
        const uint32 value = 1;
        {
            FakeDevice device;
            device.failBufferCreation = true;
            FrameConstantUploadArena arena;
            ASSERT_TRUE(arena.Initialize(&device, 256, 2, "FrameConstantArenaCreateFail"));
            FrameConstantUploadAllocation allocation;
            EXPECT_FALSE(arena.Allocate(&value, sizeof(value), allocation));
            EXPECT_FALSE(allocation.IsValid());
        }
        {
            FakeDevice device;
            device.bufferMapSucceeds = false;
            FrameConstantUploadArena arena;
            ASSERT_TRUE(arena.Initialize(&device, 256, 2, "FrameConstantArenaMapFail"));
            FrameConstantUploadAllocation allocation;
            EXPECT_FALSE(arena.Allocate(&value, sizeof(value), allocation));
            EXPECT_FALSE(allocation.IsValid());
        }
    }

    TEST(FrameConstantUploadArenaValidation,
         CommitFailureDoesNotPublishSlotAndRetryUsesANewPage)
    {
        FakeDevice device;
        FrameConstantUploadArena arena;
        ASSERT_TRUE(arena.Initialize(&device, 256, 2, "FrameConstantArenaCommitFail"));

        const uint32 committedValue = 0xCAFE0001u;
        FrameConstantUploadAllocation committed;
        ASSERT_TRUE(arena.Allocate(&committedValue, sizeof(committedValue), committed));
        auto* committedBuffer = static_cast<FakeBuffer*>(committed.buffer.Get());
        ASSERT_NE(nullptr, committedBuffer);

        committedBuffer->SetCommitSucceeds(false);
        const uint32 failedValue = 0xCAFE0002u;
        FrameConstantUploadAllocation failed;
        EXPECT_FALSE(arena.Allocate(&failedValue, sizeof(failedValue), failed));
        EXPECT_FALSE(failed.IsValid());
        EXPECT_EQ(1u, arena.GetUnusablePageCount());

        uint32 retainedValue = 0;
        std::memcpy(&retainedValue,
                    committedBuffer->GetStorage().data() + committed.dynamicOffset,
                    sizeof(retainedValue));
        EXPECT_EQ(committedValue, retainedValue);

        const uint32 retryValue = 0xCAFE0003u;
        FrameConstantUploadAllocation retry;
        ASSERT_TRUE(arena.Allocate(&retryValue, sizeof(retryValue), retry));
        EXPECT_NE(committed.pageIdentity, retry.pageIdentity);
        EXPECT_EQ(0u, retry.dynamicOffset);
        EXPECT_EQ(2u, committedBuffer->GetCommitMappedWriteCount());
    }

    TEST(MaterialSystemValidation,
         PagedMaterialConstantsStartThe8193rdUpdateAtANewPageOffsetZero)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        ASSERT_TRUE(gpuResources.Initialize(&device));
        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(
            &device, &materialLayout, &gpuResources.GetRegistry()));

        MaterialBindingResult slot8191;
        MaterialBindingResult slot8192;
        for (uint32 index = 0; index != 8193; ++index)
        {
            MaterialBindingResult binding = materialSystem.PrepareMaterialBinding({}, nullptr);
            ASSERT_TRUE(binding.IsDrawable());
            ASSERT_TRUE(binding.constantBuffer);
            ASSERT_TRUE(binding.descriptorSetRef);
            if (index == 8191)
            {
                slot8191 = std::move(binding);
            }
            else if (index == 8192)
            {
                slot8192 = std::move(binding);
            }
        }

        ASSERT_TRUE(slot8191.constantBuffer);
        ASSERT_TRUE(slot8192.constantBuffer);
        EXPECT_GT(slot8191.dynamicOffsets[0], 0u);
        EXPECT_EQ(0u, slot8192.dynamicOffsets[0]);
        EXPECT_NE(slot8191.constantBuffer.Get(), slot8192.constantBuffer.Get());
        const RHIDescriptorBinding* pageBinding = FindBinding(slot8192.descriptorSet, 0);
        ASSERT_NE(nullptr, pageBinding);
        EXPECT_EQ(slot8192.constantBuffer.Get(), pageBinding->buffer);

        materialSystem.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, ClassifiesMaterialAlphaModes)
    {
        auto opaque = std::make_shared<Material>();
        opaque->SetAlphaMode(Material::AlphaMode::Opaque);
        EXPECT_EQ(MaterialRenderMode::Opaque,
                  ClassifyMaterialRenderMode(MaterialSourceAlphaMode::Opaque));

        auto masked = std::make_shared<Material>();
        masked->SetAlphaMode(Material::AlphaMode::Mask);
        EXPECT_EQ(MaterialRenderMode::Masked,
                  ClassifyMaterialRenderMode(MaterialSourceAlphaMode::Mask));

        auto transparent = std::make_shared<Material>();
        transparent->SetAlphaMode(Material::AlphaMode::Blend);
        EXPECT_EQ(MaterialRenderMode::Transparent,
                  ClassifyMaterialRenderMode(MaterialSourceAlphaMode::Blend));

        EXPECT_EQ(MaterialPipelineVariant::Opaque,
                  GetPipelineVariantForRenderMode(MaterialRenderMode::Opaque));
        EXPECT_EQ(MaterialPipelineVariant::Masked,
                  GetPipelineVariantForRenderMode(MaterialRenderMode::Masked));
        EXPECT_EQ(MaterialPipelineVariant::Transparent,
                  GetPipelineVariantForRenderMode(MaterialRenderMode::Transparent));
    }

    TEST(MaterialSystemValidation,
         SurfacePipelinePolicyAcceptsTheGFX15RuntimeMaterialMatrix)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        ASSERT_TRUE(gpuResources.Initialize(&device));
        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(
            &device, &materialLayout, &gpuResources.GetRegistry()));

        const auto uploadDefinition = [&](uint64 id,
                                          const char* name,
                                          const MaterialDefinition& definition)
        {
            Resource::MaterialResource resource;
            resource.SetId(id);
            resource.SetName(name);
            EXPECT_TRUE(resource.SetMaterialDefinition(definition));
            return gpuResources.ResolveOrUpload(&resource);
        };
        const auto resolvePolicy = [&](RenderResourceHandle handle,
                                       MaterialShadowPolicy& outShadow)
        {
            MaterialCullMode cull = MaterialCullMode::Back;
            bool requiresUV1 = false;
            return materialSystem.ResolveSurfacePipelinePolicy(
                handle, cull, outShadow, requiresUV1);
        };

        MaterialDefinition toon;
        toon.descriptor.shadingModel = MaterialShadingModel::ToonLit;
        toon.descriptor.programFamily =
            std::string(GetMaterialProgramFamily(
                MaterialShadingModel::ToonLit));
        const RenderResourceHandle toonHandle = uploadDefinition(
            9101, "DeferredToonMaterial", toon);
        ASSERT_TRUE(toonHandle.IsValid());
        MaterialShadowPolicy shadow =
            MaterialShadowPolicy::CastAndReceive;
        EXPECT_TRUE(resolvePolicy(toonHandle, shadow));
        EXPECT_EQ(MaterialShadowPolicy::CastAndReceive, shadow);

        MaterialDefinition thin;
        thin.descriptor.shadingModel =
            MaterialShadingModel::ThinTransmission;
        thin.descriptor.programFamily =
            std::string(GetMaterialProgramFamily(
                MaterialShadingModel::ThinTransmission));
        thin.descriptor.blendMode = MaterialBlendMode::AlphaBlend;
        thin.descriptor.translucencyPhase =
            MaterialTranslucencyPhase::Standard;
        thin.descriptor.shadowPolicy = MaterialShadowPolicy::Receive;
        thin.parameters.alphaMode = MaterialSourceAlphaMode::Blend;
        thin.parameters.transmission = 1.0f;
        // The immutable V2 descriptor owns the feature identity. Keep this
        // focused policy fixture internally coherent rather than relying on a
        // legacy runtime repair of the transmission bit.
        thin.descriptor.featureMask = GetMaterialFeatureMaskV2(
            thin.parameters, thin.textureSlots);
        const RenderResourceHandle thinHandle = uploadDefinition(
            9102, "DeferredThinTransmissionMaterial", thin);
        ASSERT_TRUE(thinHandle.IsValid());
        EXPECT_TRUE(resolvePolicy(thinHandle, shadow));
        EXPECT_EQ(MaterialShadowPolicy::Receive, shadow);

        MaterialDefinition premultiplied;
        premultiplied.descriptor.blendMode =
            MaterialBlendMode::Premultiplied;
        premultiplied.descriptor.translucencyPhase =
            MaterialTranslucencyPhase::Standard;
        premultiplied.descriptor.shadowPolicy = MaterialShadowPolicy::Receive;
        premultiplied.parameters.alphaMode =
            MaterialSourceAlphaMode::Blend;
        const RenderResourceHandle premultipliedHandle = uploadDefinition(
            9103, "DeferredPremultipliedMaterial", premultiplied);
        ASSERT_TRUE(premultipliedHandle.IsValid());
        EXPECT_TRUE(resolvePolicy(premultipliedHandle, shadow));

        MaterialDefinition unlit;
        unlit.descriptor.shadingModel = MaterialShadingModel::Unlit;
        unlit.descriptor.programFamily =
            std::string(GetMaterialProgramFamily(
                MaterialShadingModel::Unlit));
        unlit.descriptor.shadowPolicy = MaterialShadowPolicy::Receive;
        unlit.parameters.workflow = MaterialSourceWorkflow::Unlit;
        const RenderResourceHandle unlitHandle = uploadDefinition(
            9104, "ImplementedUnlitReceiveMaterial", unlit);
        ASSERT_TRUE(unlitHandle.IsValid());
        EXPECT_TRUE(resolvePolicy(unlitHandle, shadow));
        EXPECT_EQ(MaterialShadowPolicy::Receive, shadow);

        MaterialDefinition invalidAdditive;
        invalidAdditive.descriptor.blendMode = MaterialBlendMode::Additive;
        invalidAdditive.descriptor.translucencyPhase =
            MaterialTranslucencyPhase::Standard;
        invalidAdditive.parameters.alphaMode = MaterialSourceAlphaMode::Blend;
        const RenderResourceHandle invalidAdditiveHandle = uploadDefinition(
            9105, "RejectedStandardAdditive", invalidAdditive);
        ASSERT_TRUE(invalidAdditiveHandle.IsValid());
        EXPECT_FALSE(resolvePolicy(invalidAdditiveHandle, shadow));

        materialSystem.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation,
         SurfacePipelinePolicyFreezesDescriptorOwnedSurfacePathEligibility)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        ASSERT_TRUE(gpuResources.Initialize(&device));
        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(
            &device, &materialLayout, &gpuResources.GetRegistry()));

        const auto uploadDefinition = [&](uint64 id,
                                          const char* name,
                                          const MaterialDefinition& definition)
        {
            Resource::MaterialResource resource;
            resource.SetId(id);
            resource.SetName(name);
            EXPECT_TRUE(resource.SetMaterialDefinition(definition));
            return gpuResources.ResolveOrUpload(&resource);
        };
        const auto resolvePath = [&](RenderResourceHandle handle,
                                     SurfacePathEligibility& outPath)
        {
            MaterialCullMode cullMode = MaterialCullMode::Back;
            MaterialShadowPolicy shadowPolicy =
                MaterialShadowPolicy::CastAndReceive;
            bool requiresUV1 = true;
            return materialSystem.ResolveSurfacePipelinePolicy(
                handle,
                cullMode,
                shadowPolicy,
                requiresUV1,
                outPath);
        };

        MaterialDefinition standardOpaque;
        const RenderResourceHandle standardOpaqueHandle = uploadDefinition(
            9161, "StandardOpaque", standardOpaque);
        ASSERT_TRUE(standardOpaqueHandle.IsValid());
        SurfacePathEligibility path = SurfacePathEligibility::Unsupported;
        EXPECT_TRUE(resolvePath(standardOpaqueHandle, path));
        EXPECT_EQ(SurfacePathEligibility::DeferredOpaque, path);

        MaterialDefinition standardMasked;
        standardMasked.descriptor.blendMode = MaterialBlendMode::Masked;
        standardMasked.parameters.alphaMode = MaterialSourceAlphaMode::Mask;
        const RenderResourceHandle standardMaskedHandle = uploadDefinition(
            9162, "StandardMasked", standardMasked);
        ASSERT_TRUE(standardMaskedHandle.IsValid());
        path = SurfacePathEligibility::Unsupported;
        EXPECT_TRUE(resolvePath(standardMaskedHandle, path));
        EXPECT_EQ(SurfacePathEligibility::DeferredOpaque, path);

        MaterialDefinition unlitOpaque;
        unlitOpaque.descriptor.shadingModel = MaterialShadingModel::Unlit;
        unlitOpaque.descriptor.programFamily = std::string(
            GetMaterialProgramFamily(MaterialShadingModel::Unlit));
        unlitOpaque.parameters.workflow = MaterialSourceWorkflow::Unlit;
        const RenderResourceHandle unlitOpaqueHandle = uploadDefinition(
            9163, "UnlitOpaque", unlitOpaque);
        ASSERT_TRUE(unlitOpaqueHandle.IsValid());
        path = SurfacePathEligibility::Unsupported;
        EXPECT_TRUE(resolvePath(unlitOpaqueHandle, path));
        EXPECT_EQ(SurfacePathEligibility::ForwardSpecialOpaque, path);

        MaterialDefinition standardTranslucent;
        standardTranslucent.descriptor.blendMode =
            MaterialBlendMode::AlphaBlend;
        standardTranslucent.descriptor.translucencyPhase =
            MaterialTranslucencyPhase::Standard;
        standardTranslucent.descriptor.shadowPolicy =
            MaterialShadowPolicy::Receive;
        standardTranslucent.parameters.alphaMode =
            MaterialSourceAlphaMode::Blend;
        const RenderResourceHandle standardTranslucentHandle = uploadDefinition(
            9164, "StandardTranslucent", standardTranslucent);
        ASSERT_TRUE(standardTranslucentHandle.IsValid());
        path = SurfacePathEligibility::Unsupported;
        EXPECT_TRUE(resolvePath(standardTranslucentHandle, path));
        EXPECT_EQ(SurfacePathEligibility::ForwardTranslucency, path);

        MaterialDefinition toon;
        toon.descriptor.shadingModel = MaterialShadingModel::ToonLit;
        toon.descriptor.programFamily = std::string(
            GetMaterialProgramFamily(MaterialShadingModel::ToonLit));
        const RenderResourceHandle toonHandle = uploadDefinition(
            9165, "DeferredToonMaterial", toon);
        ASSERT_TRUE(toonHandle.IsValid());
        path = SurfacePathEligibility::Unsupported;
        EXPECT_TRUE(resolvePath(toonHandle, path));
        EXPECT_EQ(SurfacePathEligibility::DeferredOpaque, path);

        materialSystem.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation,
         SurfacePipelinePolicyUsesOnlyImplementedAndSamplableMaterialState)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        ASSERT_TRUE(gpuResources.Initialize(&device));
        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(
            &device, &materialLayout, &gpuResources.GetRegistry()));

        const auto resolvePolicy = [&](RenderResourceHandle handle,
                                       MaterialShadowPolicy& outShadow,
                                       bool& outRequiresUV1)
        {
            MaterialCullMode cull = MaterialCullMode::Back;
            return materialSystem.ResolveSurfacePipelinePolicy(
                handle, cull, outShadow, outRequiresUV1);
        };

        auto specularGlossiness = std::make_shared<Material>(
            "UnsupportedSpecularGlossiness");
        specularGlossiness->SetWorkflow(MaterialWorkflow::SpecularGlossiness);
        Resource::MaterialResource specularGlossinessResource;
        specularGlossinessResource.SetId(9111);
        ASSERT_TRUE(specularGlossinessResource.SetMaterialData(
            specularGlossiness));
        const RenderResourceHandle specularGlossinessHandle =
            gpuResources.ResolveOrUpload(&specularGlossinessResource);
        ASSERT_TRUE(specularGlossinessHandle.IsValid());
        MaterialShadowPolicy shadow = MaterialShadowPolicy::CastAndReceive;
        bool requiresUV1 = true;
        EXPECT_FALSE(resolvePolicy(specularGlossinessHandle,
                                   shadow,
                                   requiresUV1));

        auto transparent = std::make_shared<Material>(
            "SourceTransparentReceiveOnly");
        transparent->SetAlphaMode(Material::AlphaMode::Blend);
        Resource::MaterialResource transparentResource;
        transparentResource.SetId(9112);
        ASSERT_TRUE(transparentResource.SetMaterialData(transparent));
        EXPECT_EQ(MaterialShadowPolicy::Receive,
                  transparentResource.GetMaterialDefinition()
                      .descriptor.shadowPolicy);
        const RenderResourceHandle transparentHandle =
            gpuResources.ResolveOrUpload(&transparentResource);
        ASSERT_TRUE(transparentHandle.IsValid());
        requiresUV1 = true;
        EXPECT_TRUE(resolvePolicy(transparentHandle, shadow, requiresUV1));
        EXPECT_EQ(MaterialShadowPolicy::Receive, shadow);
        EXPECT_FALSE(requiresUV1);

        MaterialDefinition transparentCaster;
        transparentCaster.descriptor.blendMode = MaterialBlendMode::AlphaBlend;
        transparentCaster.descriptor.translucencyPhase =
            MaterialTranslucencyPhase::Standard;
        transparentCaster.parameters.alphaMode = MaterialSourceAlphaMode::Blend;
        Resource::MaterialResource transparentCasterResource;
        transparentCasterResource.SetId(9113);
        ASSERT_TRUE(transparentCasterResource.SetMaterialDefinition(
            transparentCaster));
        const RenderResourceHandle transparentCasterHandle =
            gpuResources.ResolveOrUpload(&transparentCasterResource);
        ASSERT_TRUE(transparentCasterHandle.IsValid());
        EXPECT_FALSE(resolvePolicy(transparentCasterHandle,
                                   shadow,
                                   requiresUV1));

        auto fallbackUV1Material = std::make_shared<Material>(
            "FallbackUV1Material");
        fallbackUV1Material->SetBaseColorTexture(TextureInfo("fallback.png", 1));
        Resource::MaterialResource fallbackUV1Resource;
        fallbackUV1Resource.SetId(9114);
        ASSERT_TRUE(fallbackUV1Resource.SetMaterialData(fallbackUV1Material));
        const Resource::TextureHandle fallbackTexture = CreateTextureResource(9115);
        fallbackTexture->MarkDefaultFallback("test fallback UV1");
        ASSERT_TRUE(gpuResources.UploadImmediate(fallbackTexture.Get()));
        ASSERT_TRUE(fallbackUV1Resource.SetTexture("albedo", fallbackTexture));
        const RenderResourceHandle fallbackUV1Handle =
            gpuResources.ResolveOrUpload(&fallbackUV1Resource);
        ASSERT_TRUE(fallbackUV1Handle.IsValid());
        requiresUV1 = true;
        EXPECT_TRUE(resolvePolicy(fallbackUV1Handle, shadow, requiresUV1));
        EXPECT_FALSE(requiresUV1);

        materialSystem.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialBinderConvertToGPUUsesMaterialProperties)
    {
        Material material("gpu-material");
        material.SetBaseColor(0.25f, 0.5f, 0.75f, 0.9f);
        material.SetMetallicFactor(0.35f);
        material.SetRoughnessFactor(0.65f);
        material.SetNormalScale(0.8f);
        material.SetOcclusionStrength(0.7f);
        material.SetEmissiveColor({0.1f, 0.2f, 0.3f});
        material.SetEmissiveStrength(2.5f);
        material.SetAlphaMode(Material::AlphaMode::Blend);
        material.SetAlphaCutoff(0.42f);
        material.SetWorkflow(MaterialWorkflow::SpecularGlossiness);
        material.SetDoubleSided(true);

        const MaterialGPUConstants constants = MaterialBinder::ConvertToGPU(MakeMaterialSourceData(material));

        EXPECT_FLOAT_EQ(constants.baseColorFactor.x, 0.25f);
        EXPECT_FLOAT_EQ(constants.baseColorFactor.y, 0.5f);
        EXPECT_FLOAT_EQ(constants.baseColorFactor.z, 0.75f);
        EXPECT_FLOAT_EQ(constants.baseColorFactor.w, 0.9f);
        EXPECT_FLOAT_EQ(constants.metallicFactor, 0.35f);
        EXPECT_FLOAT_EQ(constants.roughnessFactor, 0.65f);
        EXPECT_FLOAT_EQ(constants.normalScale, 0.8f);
        EXPECT_FLOAT_EQ(constants.occlusionStrength, 0.7f);
        EXPECT_FLOAT_EQ(constants.emissiveColor.x, 0.1f);
        EXPECT_FLOAT_EQ(constants.emissiveColor.y, 0.2f);
        EXPECT_FLOAT_EQ(constants.emissiveColor.z, 0.3f);
        EXPECT_FLOAT_EQ(constants.emissiveStrength, 2.5f);
        EXPECT_FLOAT_EQ(constants.alphaCutoff, 0.42f);
        EXPECT_EQ(constants.alphaMode, static_cast<uint32>(MaterialGPUAlphaMode::Blend));
        EXPECT_EQ(constants.workflow, static_cast<uint32>(MaterialGPUWorkflow::SpecularGlossiness));
        EXPECT_EQ(constants.doubleSided, 1u);
    }

    TEST(MaterialSystemValidation,
         MaterialBinderEncodesDescriptorOwnedToonAndStableTableSlot)
    {
        MaterialStaticDescriptor descriptor;
        descriptor.shadingModel = MaterialShadingModel::ToonLit;
        descriptor.programFamily = std::string(
            GetMaterialProgramFamily(MaterialShadingModel::ToonLit));

        MaterialSourceData source;
        source.toonBands = 7.0f;
        source.toonSpecularThreshold = 0.61f;
        source.toonRimStrength = 1.25f;
        source.toonOutlineWidth = 2.5f;
        source.toonShadowTint = {0.2f, 0.4f, 0.8f};

        const MaterialGPUConstants constants = MaterialBinder::ConvertToGPU(
            descriptor, source, {}, 37u);
        EXPECT_EQ(constants.shadingModel, static_cast<uint32>(
            MaterialGPUShadingModel::ToonLit));
        EXPECT_EQ(constants.materialTableIndex, 37u);
        EXPECT_FLOAT_EQ(constants.toonBands, source.toonBands);
        EXPECT_FLOAT_EQ(constants.toonSpecularThreshold,
                        source.toonSpecularThreshold);
        EXPECT_FLOAT_EQ(constants.toonRimStrength, source.toonRimStrength);
        EXPECT_FLOAT_EQ(constants.toonOutlineWidth, source.toonOutlineWidth);
        EXPECT_EQ(constants.toonShadowTint,
                  (Vec4{0.2f, 0.4f, 0.8f, 0.0f}));

        const MaterialGPUConstants legacy =
            MaterialBinder::ConvertToGPU(source);
        EXPECT_EQ(legacy.shadingModel, static_cast<uint32>(
            MaterialGPUShadingModel::StandardLit));
        EXPECT_EQ(legacy.materialTableIndex, 0u);
    }

    TEST(MaterialSystemValidation, ToonDiffuseQuantizationBoundaryReferenceMatchesContract)
    {
        EXPECT_FLOAT_EQ(
            0.0f, EvaluateToonDiffuseQuantizationReference(0.0f, 4.0f));
        EXPECT_FLOAT_EQ(
            0.0f, EvaluateToonDiffuseQuantizationReference(0.249f, 4.0f));
        EXPECT_FLOAT_EQ(
            1.0f / 3.0f,
            EvaluateToonDiffuseQuantizationReference(0.25f, 4.0f));
        EXPECT_FLOAT_EQ(
            2.0f / 3.0f,
            EvaluateToonDiffuseQuantizationReference(0.50f, 4.0f));
        EXPECT_FLOAT_EQ(
            1.0f, EvaluateToonDiffuseQuantizationReference(0.75f, 4.0f));
        EXPECT_FLOAT_EQ(
            1.0f, EvaluateToonDiffuseQuantizationReference(1.0f, 4.0f));

        EXPECT_FLOAT_EQ(
            0.0f, EvaluateToonDiffuseQuantizationReference(0.0f, 1.0f));
        EXPECT_FLOAT_EQ(
            0.73f, EvaluateToonDiffuseQuantizationReference(0.73f, 1.0f));

        EXPECT_FLOAT_EQ(
            0.5f, EvaluateToonDiffuseQuantizationReference(0.60f, 3.49f));
        EXPECT_FLOAT_EQ(
            2.0f / 3.0f,
            EvaluateToonDiffuseQuantizationReference(0.60f, 3.5f));

        EXPECT_FLOAT_EQ(
            1.0f, EvaluateToonDiffuseQuantizationReference(1.0f, 65.0f));
    }

    TEST(MaterialSystemValidation,
         MaterialBinderPacksPerSlotUVTransformsIntoTheSharedGPUABI)
    {
        MaterialSourceData source;
        std::array<MaterialUploadTextureBinding, 2> bindings{};
        bindings[0].slot = MaterialUploadTextureSlot::BaseColor;
        bindings[0].uvSet = 0;
        bindings[0].scale = Vec2(2.0f, 3.0f);
        bindings[0].offset = Vec2(0.25f, 0.5f);
        bindings[0].rotation = 0.0f;
        bindings[1].slot = MaterialUploadTextureSlot::Normal;
        bindings[1].uvSet = 1;
        bindings[1].scale = Vec2(0.5f, 0.75f);
        bindings[1].offset = Vec2(-0.25f, 0.125f);
        bindings[1].rotation = 1.57079632679f;

        const MaterialGPUConstants constants =
            MaterialBinder::ConvertToGPU(source, bindings);
        static_assert(sizeof(MaterialGPUConstants) == 592);
        ASSERT_EQ(RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT,
                  constants.uvTransforms.size());
        EXPECT_FLOAT_EQ(2.0f, constants.uvTransforms[0].scaleOffset.x);
        EXPECT_FLOAT_EQ(3.0f, constants.uvTransforms[0].scaleOffset.y);
        EXPECT_FLOAT_EQ(0.25f, constants.uvTransforms[0].scaleOffset.z);
        EXPECT_FLOAT_EQ(0.5f, constants.uvTransforms[0].scaleOffset.w);
        EXPECT_NEAR(0.0f,
                    constants.uvTransforms[1].rotationUVSet.x,
                    0.00001f);
        EXPECT_NEAR(1.0f,
                    constants.uvTransforms[1].rotationUVSet.y,
                    0.00001f);
        EXPECT_FLOAT_EQ(1.0f,
                        constants.uvTransforms[1].rotationUVSet.z);
        EXPECT_FLOAT_EQ(1.0f, constants.uvTransforms[4].scaleOffset.x);
        EXPECT_FLOAT_EQ(0.0f, constants.uvTransforms[4].rotationUVSet.z);
    }

    TEST(MaterialSystemValidation,
         MaterialGPUEncodingPacksV2SpecularClearcoatParametersAndExtensionTransforms)
    {
        MaterialStaticDescriptor descriptor;
        MaterialSourceData source;
        source.specularFactor = 0.65f;
        source.specularColor = {0.2f, 0.4f, 0.8f};
        source.clearcoatFactor = 0.75f;
        source.clearcoatRoughness = 0.3f;
        source.clearcoatNormalScale = 0.5f;
        source.textureFlags =
            static_cast<uint32>(MaterialTextureFlags::HasSpecular) |
            static_cast<uint32>(MaterialTextureFlags::HasSpecularColor) |
            static_cast<uint32>(MaterialTextureFlags::HasClearcoat) |
            static_cast<uint32>(MaterialTextureFlags::HasClearcoatRoughness) |
            static_cast<uint32>(MaterialTextureFlags::HasClearcoatNormal);

        std::array<MaterialUploadTextureBinding, 5> bindings{};
        const std::array slots = {
            MaterialUploadTextureSlot::Specular,
            MaterialUploadTextureSlot::SpecularColor,
            MaterialUploadTextureSlot::Clearcoat,
            MaterialUploadTextureSlot::ClearcoatRoughness,
            MaterialUploadTextureSlot::ClearcoatNormal};
        for (uint32 index = 0; index < slots.size(); ++index)
        {
            bindings[index].slot = slots[index];
            bindings[index].uvSet = static_cast<int32>(index % 2u);
            bindings[index].offset = {
                static_cast<float32>(index) * 0.1f,
                static_cast<float32>(index) * 0.2f};
        }

        const MaterialGPUConstants constants = EncodeMaterialGPUConstants(
            descriptor, source, bindings, 11u);
        EXPECT_EQ(constants.specularColorFactor,
                  (Vec4{0.2f, 0.4f, 0.8f, 0.65f}));
        EXPECT_EQ(constants.clearcoatParams,
                  (Vec4{0.75f, 0.3f, 0.5f, 0.0f}));
        EXPECT_EQ(constants.textureFlags, source.textureFlags);
        EXPECT_EQ(constants.uvTransforms[
                      static_cast<uint32>(MaterialUploadTextureSlot::SpecularColor)]
                      .rotationUVSet.z,
                  1.0f);
        EXPECT_EQ(constants.uvTransforms[
                      static_cast<uint32>(MaterialUploadTextureSlot::ClearcoatNormal)]
                      .scaleOffset.z,
                  0.4f);
        EXPECT_EQ(constants.uvTransforms.size(), 13u);
    }

    TEST(MaterialSystemValidation,
         KhronosSpecularIorAndClearcoatReferencePreservesEnergyContracts)
    {
        const auto f0FromIor = [](float ior)
        {
            const float ratio = (ior - 1.0f) / (ior + 1.0f);
            return ratio * ratio;
        };
        const auto dielectricF0 = [&f0FromIor](
                                      float ior,
                                      float color,
                                      float specularFactor)
        {
            return std::min(
                       f0FromIor(std::max(ior, 1.0f)) *
                           std::max(color, 0.0f),
                       1.0f) *
                std::clamp(specularFactor, 0.0f, 1.0f);
        };
        const auto fresnel = [](float f0, float f90, float cosine)
        {
            const float oneMinusCosine = 1.0f - std::clamp(cosine, 0.0f, 1.0f);
            return f0 + (f90 - f0) *
                oneMinusCosine * oneMinusCosine * oneMinusCosine *
                oneMinusCosine * oneMinusCosine;
        };

        EXPECT_FLOAT_EQ(dielectricF0(1.0f, 1.0f, 1.0f), 0.0f);
        EXPECT_NEAR(dielectricF0(1.5f, 1.0f, 1.0f), 0.04f, 0.00001f);
        EXPECT_NEAR(dielectricF0(2.42f, 1.0f, 1.0f), 0.1723f, 0.0002f);
        // Color is not clamped before IOR multiplication: a high authored
        // color may reach F0=1, after which the scalar factor applies.
        EXPECT_FLOAT_EQ(dielectricF0(2.42f, 10.0f, 0.5f), 0.5f);

        const float zeroSpecularF0 = dielectricF0(1.5f, 1.0f, 0.0f);
        EXPECT_FLOAT_EQ(zeroSpecularF0, 0.0f);
        EXPECT_FLOAT_EQ(fresnel(zeroSpecularF0, 0.0f, 0.0f), 0.0f);
        EXPECT_FLOAT_EQ(1.0f - fresnel(zeroSpecularF0, 0.0f, 0.5f), 1.0f);
        const float coloredTransmissionFresnel = fresnel(
            dielectricF0(1.5f, 0.25f, 1.0f), 1.0f, 0.5f);
        EXPECT_LT(coloredTransmissionFresnel, 1.0f);
        EXPECT_GT(1.0f - coloredTransmissionFresnel, 0.0f);

        const float metallic = 1.0f;
        const float metalF0 = metallic * 0.8f + (1.0f - metallic) *
            dielectricF0(1.5f, 0.1f, 0.0f);
        const float metalF90 = metallic * 1.0f + (1.0f - metallic) * 0.0f;
        EXPECT_FLOAT_EQ(metalF0, 0.8f);
        EXPECT_FLOAT_EQ(metalF90, 1.0f);

        const float clearcoatFactor = 0.0f;
        const float clearcoatFresnel = fresnel(
            0.04f * clearcoatFactor, clearcoatFactor, 0.2f);
        EXPECT_FLOAT_EQ(clearcoatFresnel, 0.0f);
        EXPECT_FLOAT_EQ(1.0f - clearcoatFresnel, 1.0f);
        const float boundedLayerEnergy =
            (1.0f - clearcoatFresnel) + clearcoatFresnel;
        EXPECT_LE(boundedLayerEnergy, 1.0f);
    }

    TEST(MaterialSystemValidation,
         MaterialGPUEncodingPreservesDescriptorAndThinTransmissionValues)
    {
        MaterialStaticDescriptor descriptor;
        descriptor.shadingModel = MaterialShadingModel::ThinTransmission;
        descriptor.blendMode = MaterialBlendMode::Premultiplied;
        descriptor.programFamily = std::string(
            GetMaterialProgramFamily(descriptor.shadingModel));
        descriptor.translucencyPhase = MaterialTranslucencyPhase::Standard;
        descriptor.shadowPolicy = MaterialShadowPolicy::Receive;

        MaterialSourceData source;
        source.alphaMode = MaterialSourceAlphaMode::Blend;
        source.transmission = 0.75f;
        source.indexOfRefraction = 1.33f;
        source.thickness = 0.125f;
        source.attenuationColor = {0.2f, 0.4f, 0.6f};
        source.attenuationDistance = 5.0f;
        source.textureFlags =
            static_cast<uint32>(MaterialTextureFlags::HasTransmission) |
            static_cast<uint32>(MaterialTextureFlags::HasThickness);

        std::array<MaterialUploadTextureBinding, 2> bindings{};
        bindings[0].slot = MaterialUploadTextureSlot::Transmission;
        bindings[0].uvSet = 1;
        bindings[0].scale = {0.5f, 0.75f};
        bindings[1].slot = MaterialUploadTextureSlot::Thickness;
        bindings[1].offset = {0.125f, 0.25f};

        const MaterialGPUConstants constants = EncodeMaterialGPUConstants(
            descriptor, source, bindings, 37u);
        EXPECT_EQ(constants.shadingModel,
                  static_cast<uint32>(MaterialGPUShadingModel::ThinTransmission));
        EXPECT_EQ(constants.blendMode,
                  static_cast<uint32>(MaterialGPUBlendMode::Premultiplied));
        EXPECT_EQ(constants.materialTableIndex, 37u);
        EXPECT_EQ(constants.thinTransmissionParams,
                  (Vec4{0.75f, 1.33f, 0.125f, 5.0f}));
        EXPECT_EQ(constants.attenuationColor,
                  (Vec4{0.2f, 0.4f, 0.6f, 0.0f}));
        EXPECT_EQ(constants.uvTransforms[
                      static_cast<uint32>(MaterialUploadTextureSlot::Transmission)]
                      .scaleOffset,
                  (Vec4{0.5f, 0.75f, 0.0f, 0.0f}));
        EXPECT_EQ(constants.uvTransforms[
                      static_cast<uint32>(MaterialUploadTextureSlot::Thickness)]
                      .scaleOffset,
                  (Vec4{1.0f, 1.0f, 0.125f, 0.25f}));
    }

    TEST(MaterialSystemValidation, MaterialBinderConvertToGPUTextureFlagsReflectOptionalTextures)
    {
        Material material("texture-flags");

        MaterialGPUConstants constants = MaterialBinder::ConvertToGPU(MakeMaterialSourceData(material));
        EXPECT_EQ(constants.textureFlags, 0u);

        material.SetBaseColorTexture(TextureInfo("base-color.png"));
        material.SetNormalTexture(TextureInfo("normal.png"));
        material.SetMetallicRoughnessTexture(TextureInfo("mr.png"));
        material.SetOcclusionTexture(TextureInfo("ao.png"));
        material.SetEmissiveTexture(TextureInfo("emissive.png"));

        constants = MaterialBinder::ConvertToGPU(MakeMaterialSourceData(material));
        const uint32 expectedFlags =
            static_cast<uint32>(MaterialTextureFlags::HasBaseColor) |
            static_cast<uint32>(MaterialTextureFlags::HasNormal) |
            static_cast<uint32>(MaterialTextureFlags::HasMetallicRoughness) |
            static_cast<uint32>(MaterialTextureFlags::HasOcclusion) |
            static_cast<uint32>(MaterialTextureFlags::HasEmissive);
        EXPECT_EQ(constants.textureFlags, expectedFlags);

        material.ClearBaseColorTexture();
        material.ClearNormalTexture();
        material.ClearMetallicRoughnessTexture();
        material.ClearOcclusionTexture();
        material.ClearEmissiveTexture();

        constants = MaterialBinder::ConvertToGPU(MakeMaterialSourceData(material));
        EXPECT_EQ(constants.textureFlags, 0u);
    }

    TEST(MaterialSystemValidation, MaterialBinderBindUpdatesConstantsButReportsUnsupported)
    {
        FakeDevice device;
        MaterialBinder binder;
        binder.Initialize(&device, nullptr);
        ASSERT_TRUE(binder.IsInitialized());
        ASSERT_NE(device.lastCreatedBuffer, nullptr);

        Material material("bind-material");
        material.SetBaseColor(0.2f, 0.3f, 0.4f, 1.0f);
        material.SetRoughnessFactor(0.55f);

        FakeCommandContext ctx;
        binder.Bind(ctx, MakeMaterialSourceData(material));

        EXPECT_EQ(binder.GetLastBindStatus(), MaterialBindStatus::Unsupported);
        EXPECT_FALSE(binder.GetLastBindMessage().empty());
        EXPECT_TRUE(Contains(binder.GetLastBindMessage(), "R5b"));

        const MaterialGPUConstants constants = ReadMaterialConstants(*device.lastCreatedBuffer);
        EXPECT_FLOAT_EQ(constants.baseColorFactor.x, 0.2f);
        EXPECT_FLOAT_EQ(constants.baseColorFactor.y, 0.3f);
        EXPECT_FLOAT_EQ(constants.baseColorFactor.z, 0.4f);
        EXPECT_FLOAT_EQ(constants.roughnessFactor, 0.55f);

        binder.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialBinderDefaultFallbackIsObservable)
    {
        FakeDevice device;
        MaterialBinder binder;
        binder.Initialize(&device, nullptr);
        ASSERT_TRUE(binder.IsInitialized());
        ASSERT_NE(device.lastCreatedBuffer, nullptr);

        FakeCommandContext ctx;
        binder.Bind(ctx, 404);

        EXPECT_EQ(binder.GetLastBindStatus(), MaterialBindStatus::BoundDefaultMaterial);
        EXPECT_FALSE(binder.GetLastBindMessage().empty());
        EXPECT_TRUE(Contains(binder.GetLastBindMessage(), "default material"));

        const MaterialGPUConstants constants = ReadMaterialConstants(*device.lastCreatedBuffer);
        EXPECT_FLOAT_EQ(constants.baseColorFactor.x, 0.8f);
        EXPECT_FLOAT_EQ(constants.roughnessFactor, 0.5f);

        binder.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialBinderInitializationFailureKeepsErrorStatus)
    {
        FakeDevice device;
        device.failBufferCreation = true;

        MaterialBinder binder;
        binder.Initialize(&device, nullptr);

        EXPECT_FALSE(binder.IsInitialized());
        EXPECT_EQ(binder.GetLastBindStatus(), MaterialBindStatus::Error);
        EXPECT_FALSE(binder.GetLastBindMessage().empty());
        EXPECT_TRUE(Contains(binder.GetLastBindMessage(), "constant buffer"));
    }

    TEST(MaterialSystemValidation, MaterialBinderMapFailureKeepsErrorForMaterialAndDefaultBind)
    {
        {
            FakeDevice device;
            device.bufferMapSucceeds = false;

            MaterialBinder binder;
            binder.Initialize(&device, nullptr);
            ASSERT_TRUE(binder.IsInitialized());

            Material material("map-fail");
            FakeCommandContext ctx;
            binder.Bind(ctx, MakeMaterialSourceData(material));

            EXPECT_EQ(binder.GetLastBindStatus(), MaterialBindStatus::Error);
            EXPECT_FALSE(binder.GetLastBindMessage().empty());
            EXPECT_TRUE(Contains(binder.GetLastBindMessage(), "map material constant buffer"));

            binder.Shutdown();
        }

        {
            FakeDevice device;
            device.bufferMapSucceeds = false;

            MaterialBinder binder;
            binder.Initialize(&device, nullptr);
            ASSERT_TRUE(binder.IsInitialized());

            FakeCommandContext ctx;
            binder.BindDefault(ctx);

            EXPECT_EQ(binder.GetLastBindStatus(), MaterialBindStatus::Error);
            EXPECT_FALSE(binder.GetLastBindMessage().empty());
            EXPECT_TRUE(Contains(binder.GetLastBindMessage(), "map material constant buffer"));

            binder.Shutdown();
        }
    }

    TEST(MaterialSystemValidation, MaterialBindingReportsNotInitialized)
    {
        MaterialSystem materialSystem;

        const MaterialBindingResult result = materialSystem.PrepareMaterialBinding({}, nullptr);

        EXPECT_EQ(MaterialBindingStatus::NotInitialized, result.status);
        EXPECT_FALSE(result.IsDrawable());
        EXPECT_TRUE(result.IsError());
        EXPECT_TRUE(Contains(result.message, "not initialized"));
        EXPECT_EQ(MaterialBindingStatus::NotInitialized, materialSystem.GetLastBindingResult().status);
    }

    TEST(MaterialSystemValidation, MaterialBindingMapFailureIsVisibleError)
    {
        FakeDevice device;
        device.bufferMapSucceeds = false;

        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);

        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(&device, &materialLayout, &gpuResources.GetRegistry()));

        const MaterialBindingResult result = materialSystem.PrepareMaterialBinding({}, nullptr);

        EXPECT_EQ(MaterialBindingStatus::Error, result.status);
        EXPECT_FALSE(result.IsDrawable());
        EXPECT_FALSE(result.constantsUpdated);
        EXPECT_TRUE(result.usedFallback);
        EXPECT_TRUE(Contains(result.message, "completion-tracked material constant page"));
        EXPECT_EQ(MaterialBindingStatus::Error, materialSystem.GetLastBindingResult().status);

        materialSystem.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialBindingDescriptorFailureFailsClosedForPagedOffset)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);

        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(&device, &materialLayout, &gpuResources.GetRegistry()));

        device.failDescriptorSetCreation = true;
        const MaterialBindingResult result = materialSystem.PrepareMaterialBinding({}, nullptr);

        EXPECT_EQ(MaterialBindingStatus::Error, result.status);
        EXPECT_FALSE(result.IsDrawable());
        EXPECT_TRUE(result.constantsUpdated);
        EXPECT_TRUE(result.usedFallback);
        EXPECT_EQ(nullptr, result.descriptorSet);
        EXPECT_TRUE(Contains(result.message, "page descriptor creation failed"));

        materialSystem.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialBindingNullMaterialUsesExplicitFallback)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);

        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(&device, &materialLayout, &gpuResources.GetRegistry()));

        const MaterialBindingResult result = materialSystem.PrepareMaterialBinding({}, nullptr);

        EXPECT_EQ(MaterialBindingStatus::Fallback, result.status);
        EXPECT_TRUE(result.IsDrawable());
        EXPECT_TRUE(result.usedFallback);
        EXPECT_NE(0u, result.descriptorContentKey);
        EXPECT_EQ(0u, result.descriptorRevision);
        EXPECT_TRUE(Contains(result.message, "fallback"));

        materialSystem.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation,
         DefaultMaterialDescriptorBindsEveryFixedTextureAndSamplerSlot)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        ASSERT_TRUE(gpuResources.Initialize(&device));

        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(
            &device, &materialLayout, &gpuResources.GetRegistry()));

        auto* defaultSet = static_cast<FakeDescriptorSet*>(
            materialSystem.GetDefaultMaterialSet());
        ASSERT_NE(nullptr, defaultSet);
        ASSERT_EQ(1u + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT * 2 + 1u,
                  defaultSet->bindings.size());

        const RHIDescriptorBinding* constants = defaultSet->FindBinding(0);
        ASSERT_NE(nullptr, constants);
        EXPECT_NE(nullptr, constants->buffer);
        for (uint32 binding = 1;
             binding <= RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
             ++binding)
        {
            const RHIDescriptorBinding* texture = defaultSet->FindBinding(binding);
            ASSERT_NE(nullptr, texture) << "Missing default texture slot " << binding;
            EXPECT_NE(nullptr, texture->textureView)
                << "Default texture slot " << binding << " is null";
        }
        for (uint32 binding = 1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
             binding <= RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT * 2;
             ++binding)
        {
            const RHIDescriptorBinding* sampler = defaultSet->FindBinding(binding);
            ASSERT_NE(nullptr, sampler) << "Missing default sampler slot " << binding;
            EXPECT_NE(nullptr, sampler->sampler)
                << "Default sampler slot " << binding << " is null";
        }
        const RHIDescriptorBinding* parameterTable = defaultSet->FindBinding(
            1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT * 2);
        ASSERT_NE(nullptr, parameterTable);
        EXPECT_NE(nullptr, parameterTable->buffer);

        materialSystem.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialBindingResidentTexturesAreReady)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        ASSERT_TRUE(gpuResources.Initialize(&device));

        ResourceViewCache viewCache;
        viewCache.Initialize(&device);

        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(&device, &materialLayout, &gpuResources.GetRegistry()));

        auto texture = CreateTextureResource(306);
        Resource::MaterialResource materialResource;
        ConfigureMaterialWithAllTextures(materialResource, texture);

        gpuResources.UploadImmediate(texture.Get());
        ASSERT_TRUE(gpuResources.IsGPUReady(texture.GetId()));

        const MaterialBindingResult result = materialSystem.PrepareMaterialBinding(gpuResources.ResolveOrUpload(&materialResource), &viewCache);

        EXPECT_EQ(MaterialBindingStatus::Ready, result.status);
        EXPECT_TRUE(result.IsDrawable());
        EXPECT_TRUE(result.constantsUpdated);
        EXPECT_FALSE(result.usedFallback);
        EXPECT_NE(materialSystem.GetDefaultMaterialSet(), result.descriptorSet);
        const uint32 expectedFlags =
            static_cast<uint32>(MaterialTextureFlags::HasBaseColor) |
            static_cast<uint32>(MaterialTextureFlags::HasNormal) |
            static_cast<uint32>(MaterialTextureFlags::HasMetallicRoughness) |
            static_cast<uint32>(MaterialTextureFlags::HasOcclusion) |
            static_cast<uint32>(MaterialTextureFlags::HasEmissive);
        EXPECT_EQ(expectedFlags, result.textureFlags);
        EXPECT_EQ(result.parameterLayoutHash,
                  GetMaterialParameterLayoutHashV2());
        EXPECT_EQ(result.featureMask, static_cast<uint64>(expectedFlags));
        EXPECT_EQ(result.shadingModel, MaterialShadingModel::StandardLit);
        EXPECT_EQ(result.surfacePathEligibility,
                  SurfacePathEligibility::DeferredOpaque);
        EXPECT_TRUE(Contains(result.materialName, "render-material["));
        EXPECT_EQ(expectedFlags, materialSystem.GetLastBindingResult().textureFlags);
        EXPECT_EQ(result.materialName,
                  materialSystem.GetLastBindingResult().materialName);
        EXPECT_TRUE(Contains(result.message, "ready"));

        materialSystem.Shutdown();
        viewCache.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialBindingDefaultOptionsKeepReadyNormalTextureEnabled)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);

        ResourceViewCache viewCache;
        viewCache.Initialize(&device);

        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(&device, &materialLayout, &gpuResources.GetRegistry()));

        auto normalTexture = CreateTextureResource(320);
        Resource::MaterialResource materialResource;
        materialResource.SetId(220);
        materialResource.SetName("NormalOnlyMaterialResource");
        materialResource.SetMaterialData(std::make_shared<Material>("NormalOnlyMaterialResource"));
        materialResource.SetTexture("normal", normalTexture);

        gpuResources.UploadImmediate(normalTexture.Get());
        ASSERT_TRUE(gpuResources.IsGPUReady(normalTexture.GetId()));

        const MaterialBindingResult result = materialSystem.PrepareMaterialBinding(gpuResources.ResolveOrUpload(&materialResource), &viewCache);
        const uint32 normalFlag = static_cast<uint32>(MaterialTextureFlags::HasNormal);

        EXPECT_EQ(MaterialBindingStatus::Ready, result.status);
        EXPECT_TRUE(result.IsDrawable());
        EXPECT_FALSE(result.usedFallback);
        EXPECT_EQ(normalFlag, result.textureFlags & normalFlag);
        EXPECT_EQ(0u, result.fallbackTextureFlags & normalFlag);

        materialSystem.Shutdown();
        viewCache.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialBindingCanDisableNormalMapWhenTangentBasisIsUnavailable)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);

        ResourceViewCache viewCache;
        viewCache.Initialize(&device);

        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(&device, &materialLayout, &gpuResources.GetRegistry()));

        auto normalTexture = CreateTextureResource(321);
        Resource::MaterialResource materialResource;
        materialResource.SetId(221);
        materialResource.SetName("NormalMapDisabledMaterialResource");
        materialResource.SetMaterialData(std::make_shared<Material>("NormalMapDisabledMaterialResource"));
        materialResource.SetTexture("normal", normalTexture);

        gpuResources.UploadImmediate(normalTexture.Get());
        ASSERT_TRUE(gpuResources.IsGPUReady(normalTexture.GetId()));

        MaterialBindingOptions options;
        options.allowNormalMap = false;
        const MaterialBindingResult result =
            materialSystem.PrepareMaterialBinding(gpuResources.ResolveOrUpload(&materialResource), &viewCache, options);
        const uint32 normalFlag = static_cast<uint32>(MaterialTextureFlags::HasNormal);

        EXPECT_EQ(MaterialBindingStatus::Fallback, result.status);
        EXPECT_TRUE(result.IsDrawable());
        EXPECT_TRUE(result.usedFallback);
        EXPECT_EQ(0u, result.textureFlags & normalFlag);
        EXPECT_EQ(normalFlag, result.fallbackTextureFlags & normalFlag);
        EXPECT_TRUE(Contains(result.message, "normal map disabled"));
        ASSERT_NE(result.constantBuffer, nullptr);
        const MaterialGPUConstants constants =
            ReadMaterialConstants(*static_cast<FakeBuffer*>(result.constantBuffer.Get()));
        EXPECT_EQ(0u, constants.textureFlags & normalFlag);

        materialSystem.Shutdown();
        viewCache.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation,
         MaterialBindingFallbackToReadyPublishesExactSemanticDescriptorEvidence)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        ASSERT_TRUE(gpuResources.Initialize(&device));

        ResourceViewCache viewCache;
        viewCache.Initialize(&device);

        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(
            &device, &materialLayout, &gpuResources.GetRegistry()));

        auto normalTexture = CreateTextureResource(322);
        Resource::MaterialResource materialResource;
        materialResource.SetId(223);
        materialResource.SetName("SemanticDescriptorEvidenceMaterial");
        materialResource.SetMaterialData(
            std::make_shared<Material>("SemanticDescriptorEvidenceMaterial"));
        materialResource.SetTexture("normal", normalTexture);
        ASSERT_TRUE(gpuResources.UploadImmediate(normalTexture.Get()));
        const RenderResourceHandle material =
            gpuResources.ResolveOrUpload(&materialResource);
        const RenderResourceHandle texture =
            gpuResources.GetHandle(normalTexture.GetId());
        ASSERT_TRUE(material.IsValid());
        ASSERT_TRUE(texture.IsValid());

        MaterialBindingOptions fallbackOptions;
        fallbackOptions.allowNormalMap = false;
        const MaterialBindingResult fallback =
            materialSystem.PrepareMaterialBinding(
                material, &viewCache, fallbackOptions);
        ASSERT_TRUE(fallback.IsDrawable());
        EXPECT_EQ(MaterialBindingStatus::Fallback, fallback.status);
        EXPECT_EQ(material, fallback.material);
        EXPECT_NE(0u, fallback.contentRevision);
        ASSERT_EQ(1u, fallback.textureEntries.size());
        EXPECT_EQ(MaterialUploadTextureSlot::Normal,
                  fallback.textureEntries[0].slot);
        EXPECT_EQ(texture, fallback.textureEntries[0].texture);
        EXPECT_NE(0u, fallback.textureEntries[0].contentRevision);
        EXPECT_TRUE(fallback.textureEntries[0].fallbackUsed);
        ASSERT_NE(0u, fallback.descriptorContentKey);
        ASSERT_NE(0u, fallback.descriptorRevision);

        const MaterialBindingResult ready = materialSystem.PrepareMaterialBinding(
            material, &viewCache);
        ASSERT_TRUE(ready.IsDrawable());
        EXPECT_EQ(MaterialBindingStatus::Ready, ready.status);
        EXPECT_EQ(material, ready.material);
        ASSERT_EQ(1u, ready.textureEntries.size());
        EXPECT_EQ(texture, ready.textureEntries[0].texture);
        EXPECT_FALSE(ready.textureEntries[0].fallbackUsed);
        EXPECT_NE(fallback.descriptorContentKey, ready.descriptorContentKey);
        EXPECT_GT(ready.descriptorRevision, fallback.descriptorRevision);

        materialSystem.Shutdown();
        viewCache.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, SharedDrawBindingsPreserveRecordedRevisionsAcrossInvalidation)
    {
        FakeDevice device;
        RenderRuntimeTestHarness resources;
        ASSERT_TRUE(resources.Initialize(&device));
        ResourceViewCache viewCache;
        viewCache.Initialize(&device);
        FakeDescriptorSetLayout layout(true);
        MaterialSystem system;
        ASSERT_TRUE(system.Initialize(&device, &layout, &resources.GetRegistry(), &viewCache));
        auto normal = CreateTextureResource(9243u);
        ASSERT_TRUE(resources.UploadImmediate(normal.Get()));
        Resource::MaterialResource source;
        source.SetId(9244u);
        source.SetMaterialData(std::make_shared<Material>());
        ASSERT_TRUE(source.SetTexture("normal", normal));
        const auto material = resources.ResolveOrUpload(&source);
        ASSERT_TRUE(material.IsValid());
        const auto texture = resources.GetHandle(normal.GetId());
        ASSERT_TRUE(texture.IsValid());

        std::shared_ptr<const MaterialBindingResult> first;
        uint64 revision = 0;
        {
            MaterialSystem::BindingBatch batch(system);
            first = batch.PrepareShared(material);
            ASSERT_TRUE(first && first->IsDrawable());
            ASSERT_EQ(MaterialBindingStatus::Ready, first->status);
            revision = first->descriptorRevision;
            ASSERT_NE(0u, revision);
            EXPECT_EQ(first, batch.PrepareShared(material));
            EXPECT_EQ(first->dynamicOffsets, batch.Prepare(material).dynamicOffsets);
            const auto suppressed = batch.PrepareShared(material, {.allowNormalMap = false});
            ASSERT_TRUE(suppressed && suppressed->IsDrawable());
            EXPECT_NE(first, suppressed);
            EXPECT_EQ(revision + 1, suppressed->descriptorRevision);
            EXPECT_EQ(suppressed, batch.PrepareShared(material, {.allowNormalMap = false}));
            const auto replay = batch.PrepareShared(material);
            ASSERT_TRUE(replay && replay->IsDrawable());
            EXPECT_NE(first, replay);
            EXPECT_EQ(first->descriptorSet, replay->descriptorSet);
            EXPECT_EQ(first->dynamicOffsets, replay->dynamicOffsets);
            EXPECT_EQ(revision + 2, replay->descriptorRevision);
            EXPECT_EQ(replay, batch.PrepareShared(material));
            EXPECT_EQ(replay->descriptorRevision, system.GetLastBindingResult().descriptorRevision);

            const auto before = resources.GetRegistry().GetContentRevision();
            ASSERT_TRUE(resources.RequestRelease(texture));
            ASSERT_EQ(before, resources.GetRegistry().GetContentRevision());
            const auto evicting = batch.PrepareShared(material);
            ASSERT_TRUE(evicting && evicting->IsDrawable());
            EXPECT_EQ(MaterialBindingStatus::Fallback, evicting->status);
            EXPECT_NE(replay, evicting);
            EXPECT_NE(evicting, batch.PrepareShared(material));
        }
        EXPECT_TRUE(first->IsDrawable());
        EXPECT_EQ(revision, first->descriptorRevision);
        EXPECT_EQ(MaterialBindingStatus::Ready, first->status);
        EXPECT_EQ(first->descriptorSet, first->descriptorSetRef.Get());
    }

    TEST(MaterialSystemValidation, BindingBatchReusesGpuSlotsAndReplaysSemanticRevisionInDrawOrder)
    {
        FakeDevice device;
        RenderRuntimeTestHarness resources;
        ASSERT_TRUE(resources.Initialize(&device));
        ResourceViewCache viewCache;
        viewCache.Initialize(&device);
        FakeDescriptorSetLayout layout(true);
        MaterialSystem system;
        ASSERT_TRUE(system.Initialize(&device, &layout, &resources.GetRegistry(), &viewCache));

        auto normal = CreateTextureResource(9241u);
        ASSERT_TRUE(resources.UploadImmediate(normal.Get()));
        Resource::MaterialResource source;
        source.SetId(9242u);
        source.SetMaterialData(std::make_shared<Material>());
        ASSERT_TRUE(source.SetTexture("normal", normal));
        const auto material = resources.ResolveOrUpload(&source);
        ASSERT_TRUE(material.IsValid());

        MaterialSystem::BindingBatch batch(system);
        const auto enabled = batch.Prepare(material);
        ASSERT_TRUE(enabled.IsDrawable());
        ASSERT_TRUE(enabled.descriptorSet->IsReadyForBinding(&layout));
        const auto suppressed = batch.Prepare(material, {.allowNormalMap = false});
        ASSERT_TRUE(suppressed.IsDrawable());
        const auto enabledAgain = batch.Prepare(material);
        const auto suppressedAgain = batch.Prepare(material, {.allowNormalMap = false});
        EXPECT_EQ(enabled.status, MaterialBindingStatus::Ready);
        EXPECT_EQ(suppressed.status, MaterialBindingStatus::Fallback);
        EXPECT_EQ(enabled.descriptorSet, enabledAgain.descriptorSet);
        EXPECT_EQ(enabled.constantBuffer.Get(), enabledAgain.constantBuffer.Get());
        EXPECT_EQ(enabled.dynamicOffsets, enabledAgain.dynamicOffsets);
        EXPECT_EQ(suppressed.descriptorSet, suppressedAgain.descriptorSet);
        EXPECT_EQ(suppressed.dynamicOffsets, suppressedAgain.dynamicOffsets);
        EXPECT_NE(enabled.dynamicOffsets, suppressed.dynamicOffsets);
        EXPECT_NE(enabled.descriptorContentKey, suppressed.descriptorContentKey);
        EXPECT_EQ(enabled.descriptorContentKey, enabledAgain.descriptorContentKey);
        EXPECT_EQ(suppressed.descriptorRevision, enabled.descriptorRevision + 1u);
        EXPECT_EQ(enabledAgain.descriptorRevision, suppressed.descriptorRevision + 1u);
        EXPECT_EQ(suppressedAgain.descriptorRevision, enabledAgain.descriptorRevision + 1u);
        EXPECT_EQ(system.GetLastBindingResult().descriptorRevision, suppressedAgain.descriptorRevision);
        EXPECT_EQ(system.GetLastBindingResult().descriptorSet, suppressedAgain.descriptorSet);

        RHIBufferDesc tableDesc;
        tableDesc.size = sizeof(MaterialGPUConstants);
        tableDesc.stride = sizeof(MaterialGPUConstants);
        tableDesc.usage = RHIBufferUsage::ShaderResource | RHIBufferUsage::Structured;
        tableDesc.memoryType = RHIMemoryType::Upload;
        const auto table = device.CreateBuffer(tableDesc);
        ASSERT_TRUE(table);
        const MaterialBindingOptions tableOptions{.materialParameterTable = table.Get()};
        const auto tableBinding = batch.Prepare(material, tableOptions);
        const auto tableAgain = batch.Prepare(material, tableOptions);
        ASSERT_TRUE(tableBinding.IsDrawable());
        EXPECT_NE(tableBinding.descriptorSet, enabled.descriptorSet);
        EXPECT_EQ(tableBinding.descriptorSet, tableAgain.descriptorSet);
        EXPECT_EQ(tableBinding.dynamicOffsets, tableAgain.dynamicOffsets);
        EXPECT_EQ(tableBinding.descriptorRevision, tableAgain.descriptorRevision);
        EXPECT_EQ(tableBinding.descriptorContentKey, enabled.descriptorContentKey);
        const auto* tableEntry = FindBinding(tableBinding.descriptorSet,
            RVX_MATERIAL_DESCRIPTOR_PARAMETER_TABLE_BINDING);
        ASSERT_NE(tableEntry, nullptr);
        EXPECT_EQ(tableEntry->buffer, table.Get());

        auto* uploaded = static_cast<FakeBuffer*>(enabled.constantBuffer.Get());
        ASSERT_NE(uploaded, nullptr);
        EXPECT_EQ(uploaded->GetCommitMappedWriteCount(), 3u);
        const auto standalone = system.PrepareMaterialBinding(material, nullptr);
        const auto standaloneAgain = system.PrepareMaterialBinding(material, nullptr);
        ASSERT_TRUE(standalone.IsDrawable());
        ASSERT_TRUE(standaloneAgain.IsDrawable());
        EXPECT_NE(standalone.dynamicOffsets, standaloneAgain.dynamicOffsets);
        EXPECT_EQ(uploaded->GetCommitMappedWriteCount(), 5u);
    }

    MaterialDefinition MakeSheenTransport(float roughness)
    {
        MaterialDefinition definition;
        auto& parameters = definition.parameters;
        parameters.transport.flags = RVX_MATERIAL_TRANSPORT_SHEEN;
        parameters.transport.sheenColor = {0.2f, 0.4f, 0.6f};
        parameters.transport.sheenRoughness = roughness;
        definition.descriptor.featureMask = GetMaterialFeatureMask(parameters, definition.textureSlots);
        definition.descriptor.parameterLayoutHash = GetMaterialParameterLayoutHash(parameters);
        return definition;
    }

    TEST(MaterialSystemValidation, TransportDirectPagesKeepV2PrefixAndRejectInstanceTables)
    {
        static_assert(sizeof(MaterialGPUConstants) == 592);
        static_assert(sizeof(MaterialGPUConstantsV3) == 688);
        FakeDevice device;
        RenderRuntimeTestHarness resources;
        ASSERT_TRUE(resources.Initialize(&device));
        ResourceViewCache views;
        views.Initialize(&device);
        RHIDescriptorSetLayoutRef layout(new FakeDescriptorSetLayout(true));
        MaterialSystem system;
        ASSERT_TRUE(system.Initialize(&device, layout.Get(), &resources.GetRegistry(), &views));
        Resource::MaterialResource base, extended;
        base.SetId(9291);
        extended.SetId(9292);
        const auto definition = MakeSheenTransport(0.35f);
        ASSERT_TRUE(base.SetMaterialDefinition(MaterialDefinition{}));
        ASSERT_TRUE(extended.SetMaterialDefinition(definition));
        const auto legacy = resources.ResolveOrUpload(&base);
        const auto material = resources.ResolveOrUpload(&extended);
        ASSERT_TRUE(legacy.IsValid() && material.IsValid());
        system.BeginFrame();

        MaterialCullMode cull{};
        MaterialShadowPolicy shadow{};
        SurfacePathEligibility path{};
        MaterialBlendMode blend{};
        MaterialShadingModel shading{};
        int32 priority = 0;
        bool needsUV1 = false;
        bool transport = false;
        auto resolve = [&](RenderResourceHandle handle)
        {
            return system.ResolveSurfacePipelinePolicy(handle, cull, shadow, needsUV1,
                                                       path, blend, shading, priority, &transport);
        };
        ASSERT_TRUE(resolve(material));
        EXPECT_TRUE(transport);
        EXPECT_EQ(path, SurfacePathEligibility::ForwardSpecialOpaque);
        EXPECT_FALSE(resolve({}));
        EXPECT_FALSE(transport);
        ASSERT_TRUE(resolve(legacy));
        EXPECT_FALSE(transport);
        EXPECT_EQ(path, SurfacePathEligibility::DeferredOpaque);

        const auto first = system.PrepareMaterialBinding(legacy, &views);
        const auto second = system.PrepareMaterialBinding(material, &views);
        ASSERT_TRUE(first.IsDrawable() && second.IsDrawable());
        EXPECT_EQ(first.parameterLayoutHash, GetMaterialParameterLayoutHashV2());
        EXPECT_EQ(second.parameterLayoutHash, GetMaterialParameterLayoutHashV3());
        EXPECT_EQ(second.featureMask, definition.descriptor.featureMask);
        EXPECT_EQ(second.dynamicOffsets[0] - first.dynamicOffsets[0], 768U);
        ASSERT_EQ(first.constantBuffer.Get(), second.constantBuffer.Get());
        const auto& bytes = static_cast<FakeBuffer*>(first.constantBuffer.Get())->GetStorage();
        const auto baseGPU = EncodeMaterialGPUConstants({}, {}, {}, legacy.slot);
        const auto extendedGPU = EncodeMaterialGPUConstants(
            definition.descriptor, definition.parameters, {}, material.slot);
        const auto suffix = EncodeMaterialTransportParameters(definition.parameters);
        ASSERT_GE(bytes.size(), second.dynamicOffsets[0] + sizeof(MaterialGPUConstantsV3));
        EXPECT_EQ(std::memcmp(bytes.data() + first.dynamicOffsets[0], &baseGPU, sizeof(baseGPU)), 0);
        EXPECT_TRUE(std::all_of(bytes.begin() + first.dynamicOffsets[0] + sizeof(baseGPU),
                                bytes.begin() + second.dynamicOffsets[0], [](uint8 v) { return v == 0; }));
        const auto* bound = bytes.data() + second.dynamicOffsets[0];
        EXPECT_EQ(std::memcmp(bound, &extendedGPU, sizeof(extendedGPU)), 0);
        EXPECT_EQ(std::memcmp(bound + sizeof(extendedGPU), &suffix, sizeof(suffix)), 0);
        auto contradictory = second;
        contradictory.parameterLayoutHash = GetMaterialParameterLayoutHashV2();
        EXPECT_FALSE(contradictory.IsDrawable());
        contradictory = first;
        contradictory.featureMask = second.featureMask;
        EXPECT_FALSE(contradictory.IsDrawable());

        EXPECT_TRUE(system.ResolveInstanceBindingKey(legacy).parameterTableCompatible);
        EXPECT_FALSE(system.ResolveInstanceBindingKey(material).parameterTableCompatible);
        const std::array requests = {MaterialParameterTableEntryRequest{legacy},
                                     MaterialParameterTableEntryRequest{material}};
        MaterialParameterTableSnapshot table;
        EXPECT_FALSE(system.CreateMaterialParameterTableSnapshot(requests, &views, table));
        EXPECT_FALSE(table.IsValid());
        const std::array all = {legacy, material};
        ASSERT_TRUE(system.CreateMaterialClassificationTableSnapshot(all, table));
        ASSERT_TRUE(table.IsValid());
        EXPECT_EQ(table.stride, sizeof(MaterialGPUConstants));
        EXPECT_FALSE(table.containsResolvedRasterBindingEvidence);
        EXPECT_EQ(table.valueOnlyRowEvidence[material.slot].parameterLayoutHash,
                  GetMaterialParameterLayoutHashV3());
        const auto& rows = static_cast<FakeBuffer*>(table.buffer.Get())->GetStorage();
        EXPECT_EQ(std::memcmp(rows.data() + material.slot * sizeof(MaterialGPUConstants),
                              &extendedGPU, sizeof(extendedGPU)), 0);
        const MaterialBindingOptions instanced{.materialParameterTable = table.buffer.Get()};
        EXPECT_FALSE(system.PrepareMaterialBinding(material, &views, instanced).IsDrawable());
        MaterialBindingSnapshot snapshot;
        EXPECT_FALSE(system.CreateMaterialBindingSnapshot(material, &views, instanced, snapshot));
        EXPECT_FALSE(snapshot.IsDrawable());
        ASSERT_TRUE(system.CreateMaterialBindingSnapshot(material, &views, {}, snapshot));
        EXPECT_EQ(snapshot.binding.descriptorContentKey, second.descriptorContentKey);
        EXPECT_EQ(snapshot.binding.descriptorRevision, second.descriptorRevision);
        EXPECT_EQ(snapshot.constantBuffer->GetSize(), 768U);
        const auto& copied = static_cast<FakeBuffer*>(snapshot.constantBuffer.Get())->GetStorage();
        EXPECT_EQ(std::memcmp(copied.data(), bound, sizeof(MaterialGPUConstantsV3)), 0);
        system.ReleaseUnsubmittedMaterialConstants();
    }

    TEST(MaterialSystemValidation, TransportParametersChangeSemanticEvidenceForTheSameAsset)
    {
        std::array<uint64, 3> direct{}, classification{};
        for (size_t i = 0; i < direct.size(); ++i)
        {
            // Separate identical registries keep identity, revision and table slot fixed.
            FakeDevice device;
            RenderRuntimeTestHarness resources;
            ASSERT_TRUE(resources.Initialize(&device));
            ResourceViewCache views;
            views.Initialize(&device);
            RHIDescriptorSetLayoutRef layout(new FakeDescriptorSetLayout(true));
            MaterialSystem system;
            ASSERT_TRUE(system.Initialize(&device, layout.Get(), &resources.GetRegistry(), &views));
            Resource::MaterialResource source;
            source.SetId(9293);
            ASSERT_TRUE(source.SetMaterialDefinition(MakeSheenTransport(i == 1 ? 0.85f : 0.25f)));
            const auto material = resources.ResolveOrUpload(&source);
            ASSERT_TRUE(material.IsValid());
            system.BeginFrame();
            const auto binding = system.PrepareMaterialBinding(material, &views);
            ASSERT_TRUE(binding.IsDrawable());
            direct[i] = binding.descriptorContentKey;
            MaterialParameterTableSnapshot table;
            const std::array materials = {material};
            ASSERT_TRUE(system.CreateMaterialClassificationTableSnapshot(materials, table));
            classification[i] = table.rasterMaterialSemanticKeysBySlot[material.slot];
            system.ReleaseUnsubmittedMaterialConstants();
        }
        for (const auto& keys : {direct, classification})
        {
            EXPECT_NE(keys[0], 0U);
            EXPECT_NE(keys[0], keys[1]);
            EXPECT_EQ(keys[0], keys[2]);
        }
    }

    MaterialDefinition MakeSolidTransport()
    {
        MaterialDefinition solid;
        solid.descriptor.shadingModel = MaterialShadingModel::ThinTransmission;
        solid.descriptor.programFamily = GetMaterialProgramFamily(solid.descriptor.shadingModel);
        solid.descriptor.blendMode = MaterialBlendMode::AlphaBlend;
        solid.descriptor.translucencyPhase = MaterialTranslucencyPhase::Standard;
        solid.descriptor.shadowPolicy = MaterialShadowPolicy::Receive;
        solid.parameters.alphaMode = MaterialSourceAlphaMode::Blend;
        solid.parameters.transmission = 0.8f;
        solid.parameters.thickness = 0.1f;
        solid.parameters.transport.flags = RVX_MATERIAL_TRANSPORT_SOLID;
        solid.descriptor.featureMask = GetMaterialFeatureMask(solid.parameters, solid.textureSlots);
        solid.descriptor.parameterLayoutHash = GetMaterialParameterLayoutHashV3();
        return solid;
    }

    MaterialSolidBoxGPUParameters MakeSolidBindingBox()
    {
        MaterialSolidBoxGPUParameters box;
        box.minimumVersion = {-1.0f, -2.0f, -3.0f, 1.0f};
        box.maximumOrientation = {1.0f, 2.0f, 3.0f, 1.0f};
        box.worldToLocal[0] = {1.0f, 0.0f, 0.0f, 4.0f};
        box.worldToLocal[1] = {0.0f, 2.0f, 0.0f, 0.0f};
        box.worldToLocal[2] = {0.0f, 0.0f, 0.5f, 0.0f};
        return box;
    }

    TEST(MaterialSystemValidation, TransportSolidTransparentSnapshotRetainsExactExtendedBytes)
    {
        FakeDevice device;
        RenderRuntimeTestHarness resources;
        ASSERT_TRUE(resources.Initialize(&device));
        ResourceViewCache views;
        views.Initialize(&device);
        RHIDescriptorSetLayoutRef layout(new FakeDescriptorSetLayout(true));
        RenderSubmissionTracker tracker;
        ASSERT_TRUE(tracker.Initialize(&device));
        MaterialSystem system;
        ASSERT_TRUE(system.Initialize(&device, layout.Get(), &resources.GetRegistry(), &views));
        system.SetMaterialConstantSubmissionTracker(&tracker);
        const auto solid = MakeSolidTransport();
        Resource::MaterialResource source;
        source.SetId(9294);
        ASSERT_TRUE(source.SetMaterialDefinition(solid));
        Resource::TextureHandle normal(new Resource::TextureResource());
        normal->SetId(9295);
        Resource::TextureMetadata metadata;
        metadata.width = 4;
        metadata.height = 4;
        metadata.format = Resource::TextureFormat::BC5;
        metadata.isSRGB = false;
        normal->SetData(std::vector<uint8>(16, 0x33), metadata);
        ASSERT_TRUE(resources.UploadImmediate(normal.Get()));
        ASSERT_TRUE(source.SetTexture("normal", normal));
        const auto material = resources.ResolveOrUpload(&source);
        ASSERT_TRUE(material.IsValid());
        system.BeginFrame();
        TransparentMaterialBindingSnapshot first, repeated, mirrored;
        const auto original = MakeSolidBindingBox();
        auto box = original;
        ASSERT_TRUE(first.Prepare(system, material, {.solidBox = &box}));
        ASSERT_TRUE(repeated.Prepare(system, material, {.solidBox = &box}));
        EXPECT_NE(first.constantBuffer.Get(), repeated.constantBuffer.Get());
        EXPECT_NE(first.descriptorSet.Get(), repeated.descriptorSet.Get());
        EXPECT_EQ(first.binding.descriptorRevision, repeated.binding.descriptorRevision);
        box.worldToLocal[0] = {-1.0f, 0.0f, 0.0f, 7.0f};
        box.maximumOrientation.w = -1.0f;
        ASSERT_TRUE(mirrored.Prepare(system, material, {.solidBox = &box}));
        EXPECT_NE(first.constantBuffer.Get(), mirrored.constantBuffer.Get());
        EXPECT_NE(first.descriptorSet.Get(), mirrored.descriptorSet.Get());
        EXPECT_NE(first.binding.descriptorContentKey, mirrored.binding.descriptorContentKey);
        EXPECT_EQ(mirrored.binding.descriptorRevision, first.binding.descriptorRevision + 1U);
        const auto& mirroredData = static_cast<FakeBuffer*>(mirrored.constantBuffer.Get())->GetStorage();
        ASSERT_EQ(mirroredData.size(), sizeof(MaterialSolidGPUConstants));
        EXPECT_EQ(std::memcmp(mirroredData.data() + offsetof(MaterialSolidGPUConstants, box),
                              &box, sizeof(box)), 0);
        box = {};
        EXPECT_EQ(first.binding.parameterLayoutHash, GetMaterialParameterLayoutHashV3());
        EXPECT_EQ(first.binding.surfacePathEligibility, SurfacePathEligibility::ForwardTranslucency);
        EXPECT_EQ(first.binding.descriptorContentKey, repeated.binding.descriptorContentKey);
        const auto direct = system.PrepareMaterialBinding(material, &views);
        ASSERT_TRUE(direct.IsDrawable());
        EXPECT_NE(first.binding.descriptorContentKey, direct.descriptorContentKey);
        const auto& page = static_cast<FakeBuffer*>(direct.constantBuffer.Get())->GetStorage();
        const auto& recorded = static_cast<FakeBuffer*>(first.constantBuffer.Get())->GetStorage();
        ASSERT_GE(page.size(), direct.dynamicOffsets[0] + sizeof(MaterialGPUConstantsV3));
        ASSERT_EQ(recorded.size(), sizeof(MaterialSolidGPUConstants));
        const auto* cb = FindBinding(first.descriptorSet.Get(), RVX_MATERIAL_DESCRIPTOR_CONSTANT_BUFFER_BINDING);
        ASSERT_NE(cb, nullptr);
        EXPECT_EQ(cb->range, sizeof(MaterialSolidGPUConstants));
        EXPECT_EQ(std::memcmp(page.data() + direct.dynamicOffsets[0], recorded.data(), sizeof(MaterialGPUConstantsV3)), 0);
        system.ReleaseUnsubmittedMaterialConstants();
        system.Shutdown();
        const auto& bytes = static_cast<FakeBuffer*>(first.constantBuffer.Get())->GetStorage();
        ASSERT_EQ(bytes.size(), sizeof(MaterialSolidGPUConstants));
        EXPECT_EQ(std::memcmp(bytes.data() + offsetof(MaterialSolidGPUConstants, box),
                              &original, sizeof(original)), 0);
        MaterialGPUConstantsV3 captured;
        std::memcpy(&captured, bytes.data(), sizeof(captured));
        EXPECT_EQ(captured.transport.header[0], 1U);
        EXPECT_EQ(captured.transport.header[1], RVX_MATERIAL_TRANSPORT_SOLID);
        EXPECT_FLOAT_EQ(captured.base.thinTransmissionParams.z, solid.parameters.thickness);
        EXPECT_FLOAT_EQ(captured.base.uvTransforms[static_cast<size_t>(MaterialUploadTextureSlot::Normal)]
                            .rotationUVSet.w,
                        static_cast<float>(MaterialNormalMapEncoding::XYUnorm));
    }

    TEST(MaterialSystemValidation, TransportSolidRejectsMissingMalformedAndMisroutedBoxProof)
    {
        FakeDevice device;
        RenderRuntimeTestHarness resources;
        ASSERT_TRUE(resources.Initialize(&device));
        ResourceViewCache views;
        views.Initialize(&device);
        RHIDescriptorSetLayoutRef layout(new FakeDescriptorSetLayout(true));
        MaterialSystem system;
        ASSERT_TRUE(system.Initialize(&device, layout.Get(), &resources.GetRegistry(), &views));
        Resource::MaterialResource source, plain, sheen;
        source.SetId(9296);
        plain.SetId(9297);
        sheen.SetId(9298);
        ASSERT_TRUE(source.SetMaterialDefinition(MakeSolidTransport()));
        ASSERT_TRUE(plain.SetMaterialDefinition(MaterialDefinition{}));
        ASSERT_TRUE(sheen.SetMaterialDefinition(MakeSheenTransport(0.4f)));
        const auto material = resources.ResolveOrUpload(&source);
        const auto legacy = resources.ResolveOrUpload(&plain);
        const auto fabric = resources.ResolveOrUpload(&sheen);
        ASSERT_TRUE(material.IsValid() && legacy.IsValid() && fabric.IsValid());
        system.BeginFrame();

        TransparentMaterialBindingSnapshot snapshot;
        auto box = MakeSolidBindingBox();
        ASSERT_TRUE(snapshot.Prepare(system, material, {.solidBox = &box}));
        EXPECT_FALSE(snapshot.Prepare(system, material));
        EXPECT_FALSE(snapshot.IsDrawable());
        EXPECT_EQ(system.GetLastBindingResult().status, MaterialBindingStatus::Error);
        for (const auto other : {legacy, fabric, RenderResourceHandle{}})
            EXPECT_FALSE(snapshot.Prepare(system, other, {.solidBox = &box}));

        const auto reject = [&](const auto& mutate)
        {
            auto invalid = MakeSolidBindingBox();
            mutate(invalid);
            EXPECT_FALSE(snapshot.Prepare(system, material, {.solidBox = &invalid}));
            EXPECT_FALSE(snapshot.IsDrawable());
        };
        reject([](auto& v) { v.minimumVersion.w = 0.0f; });
        reject([](auto& v) { v.maximumOrientation.w = -1.0f; });
        reject([](auto& v) { v.maximumOrientation.x = v.minimumVersion.x; });
        reject([](auto& v) { v.worldToLocal[1] = v.worldToLocal[2]; });
        reject([](auto& v) { v.worldToLocal[0].w = std::numeric_limits<float>::infinity(); });
        reject([](auto& v) { v.minimumVersion.z = std::numeric_limits<float>::quiet_NaN(); });

        // Auxiliary snapshots may read the material prefix, never a per-object box.
        MaterialBindingSnapshot auxiliary;
        ASSERT_TRUE(system.CreateMaterialBindingSnapshot(material, &views, {}, auxiliary));
        EXPECT_FALSE(system.CreateMaterialBindingSnapshot(material, &views, {.solidBox = &box}, auxiliary));
        EXPECT_FALSE(auxiliary.IsDrawable());
        MaterialSystem::BindingBatch batch(system);
        ASSERT_TRUE(batch.Prepare(legacy).IsDrawable());
        EXPECT_FALSE(batch.Prepare(legacy, {.solidBox = &box}).IsDrawable());
        EXPECT_FALSE(system.PrepareMaterialBinding(material, &views, {.solidBox = &box}).IsDrawable());
        system.ReleaseUnsubmittedMaterialConstants();
    }

    TEST(MaterialSystemValidation, PublicMaterialSnapshotsOwnTheBoundTableWithoutSharingRecordingPages)
    {
        FakeDevice device;
        RenderRuntimeTestHarness resources;
        ASSERT_TRUE(resources.Initialize(&device));
        ResourceViewCache views;
        views.Initialize(&device);
        RHIDescriptorSetLayoutRef layout(new FakeDescriptorSetLayout(true));
        MaterialSystem system;
        ASSERT_TRUE(system.Initialize(&device, layout.Get(), &resources.GetRegistry(), &views));
        Resource::MaterialResource source;
        source.SetId(9275U);
        source.SetMaterialData(std::make_shared<Material>());
        const auto material = resources.ResolveOrUpload(&source);
        ASSERT_TRUE(material.IsValid());
        system.BeginFrame();
        MaterialBindingSnapshot first, second, custom;
        ASSERT_TRUE(system.CreateMaterialBindingSnapshot(material, nullptr, {}, first));
        ASSERT_TRUE(system.CreateMaterialBindingSnapshot(material, nullptr, {}, second));
        ASSERT_TRUE(first.parameterTable);
        EXPECT_EQ(first.parameterTable.Get(), second.parameterTable.Get());
        EXPECT_NE(first.constantBuffer.Get(), second.constantBuffer.Get());
        EXPECT_NE(first.descriptorSet.Get(), second.descriptorSet.Get());
        RHIBufferDesc desc;
        desc.size = desc.stride = sizeof(MaterialGPUConstants);
        desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        desc.memoryType = RHIMemoryType::Upload;
        auto table = device.CreateBuffer(desc);
        ASSERT_TRUE(system.CreateMaterialBindingSnapshot(
            material, nullptr, {.materialParameterTable = table.Get()}, custom));
        ASSERT_EQ(custom.parameterTable.Get(), table.Get());
        table.Reset();
        device.retainedBuffers.clear();
        system.ReleaseUnsubmittedMaterialConstants();
        system.Shutdown();
        for (const auto* snapshot : {&first, &custom})
        {
            const auto* set = static_cast<FakeDescriptorSet*>(snapshot->descriptorSet.Get());
            const auto* bound = set->FindBinding(RVX_MATERIAL_DESCRIPTOR_PARAMETER_TABLE_BINDING);
            ASSERT_NE(bound, nullptr);
            ASSERT_EQ(bound->buffer, snapshot->parameterTable.Get());
            EXPECT_EQ(snapshot->parameterTable->GetSize(), sizeof(MaterialGPUConstants));
        }
    }

    class MaterialPageDescriptorValidation : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            ASSERT_TRUE(resources.Initialize(&device));
            views.Initialize(&device);
            fenceIndex = device.retainedFences.size();
            ASSERT_TRUE(tracker.Initialize(&device));
            ASSERT_LT(fenceIndex, device.retainedFences.size());
            ASSERT_TRUE(system.Initialize(&device, layout.Get(), &resources.GetRegistry(), &views));
            system.SetMaterialConstantSubmissionTracker(&tracker);
            auto normal = CreateTextureResource(9281u);
            ASSERT_TRUE(resources.UploadImmediate(normal.Get()));
            texture = resources.GetHandle(normal.GetId());
            source.SetId(9282u);
            source.SetMaterialData(std::make_shared<Material>());
            ASSERT_TRUE(source.SetTexture("normal", normal));
            material = resources.ResolveOrUpload(&source);
            ASSERT_TRUE(material.IsValid() && texture.IsValid());
        }

        void TearDown() override
        {
            system.Shutdown();
            tracker.Shutdown();
        }

        GPUCompletionToken Submit()
        {
            FakeCommandContext context;
            GPUCompletionToken completion;
            EXPECT_TRUE(InsertGPUCompletionPoint(completion, tracker.Submit(&context)));
            EXPECT_TRUE(system.NotifyMaterialConstantSubmission(completion));
            return completion;
        }

        MaterialBindingResult Bind(MaterialBindingOptions options = {})
        {
            return system.PrepareMaterialBinding(material, &views, options);
        }

        FakeDevice device;
        RenderRuntimeTestHarness resources;
        ResourceViewCache views;
        RHIDescriptorSetLayoutRef layout{new FakeDescriptorSetLayout(true)};
        RenderSubmissionTracker tracker;
        MaterialSystem system;
        Resource::MaterialResource source;
        RenderResourceHandle texture;
        RenderResourceHandle material;
        size_t fenceIndex = 0;
    };

    TEST_F(MaterialPageDescriptorValidation, StaticReplayKeepsOriginalSlotsThroughGraphRetirement)
    {
        device.deferFenceCompletion = true;
        system.BeginFrame();
        auto batch = std::make_unique<MaterialSystem::BindingBatch>(system);
        const auto first = batch->PrepareShared(material);
        ASSERT_TRUE(first->IsDrawable() && !first->usedFallback);
        auto firstGraph = batch->PinForReplay();
        ASSERT_TRUE(firstGraph);
        EXPECT_FALSE(batch->ResumeForReplay(system));
        auto* page = static_cast<FakeBuffer*>(first->constantBuffer.Get());
        const auto writes = page->GetCommitMappedWriteCount();
        const auto original = page->GetStorage();
        const auto submitted = Submit();
        views.NotifySubmission(submitted);
        ASSERT_EQ(GPUCompletionStatus::Pending, tracker.Query(submitted));
        system.BeginFrame();
        auto replayGraph = batch->ResumeForReplay(system);
        ASSERT_TRUE(replayGraph);
        EXPECT_EQ(firstGraph.Get(), replayGraph.Get());
        const auto hits = views.GetStats().cacheHits;
        EXPECT_EQ(first, batch->PrepareShared(material));
        EXPECT_EQ(first, batch->PrepareShared(material));
        EXPECT_EQ(hits + 1, views.GetStats().cacheHits);
        EXPECT_TRUE(batch->UsesReplayOwner());
        EXPECT_EQ(writes, page->GetCommitMappedWriteCount());
        EXPECT_EQ(first->descriptorRevision, system.GetLastBindingResult().descriptorRevision);
        const auto replayed = Submit();
        batch.reset();
        firstGraph.Reset();
        device.retainedFences[fenceIndex]->Signal(submitted.points[0].value);
        ASSERT_EQ(GPUCompletionStatus::Pending, tracker.Query(replayed));
        system.BeginFrame();
        const auto another = Bind();
        ASSERT_TRUE(another.IsDrawable());
        EXPECT_NE(first->constantBuffer, another.constantBuffer);
        EXPECT_EQ(original, page->GetStorage());
        system.ReleaseUnsubmittedMaterialConstants();
        device.retainedFences[fenceIndex]->Signal(replayed.points[0].value);
        ASSERT_EQ(GPUCompletionStatus::Completed, tracker.Query(replayed));
        replayGraph.Reset();
        system.BeginFrame();
        EXPECT_EQ(first->constantBuffer, Bind().constantBuffer);
    }

    TEST_F(MaterialPageDescriptorValidation, StaticReplayRechecksTextureAndPreservesOrderedEvidence)
    {
        system.BeginFrame();
        MaterialSystem::BindingBatch batch(system);
        const auto first = batch.PrepareShared(material);
        ASSERT_TRUE(first->IsDrawable());
        auto graph = batch.PinForReplay();
        ASSERT_TRUE(graph);
        Submit();
        system.BeginFrame();
        auto replay = batch.ResumeForReplay(system);
        ASSERT_TRUE(replay);
        const auto suppressed = Bind({.allowNormalMap = false});
        ASSERT_TRUE(suppressed.IsDrawable() && suppressed.usedFallback);
        const auto ordered = batch.PrepareShared(material);
        ASSERT_TRUE(ordered->IsDrawable());
        EXPECT_EQ(first->descriptorSet, ordered->descriptorSet);
        EXPECT_EQ(first->dynamicOffsets, ordered->dynamicOffsets);
        EXPECT_EQ(first->descriptorRevision + 2, ordered->descriptorRevision);
        EXPECT_EQ(ordered->descriptorRevision, system.GetLastBindingResult().descriptorRevision);
        EXPECT_TRUE(batch.UsesReplayOwner());
        const auto revision = resources.GetRegistry().GetContentRevision();
        ASSERT_TRUE(resources.RequestRelease(texture));
        ASSERT_EQ(revision, resources.GetRegistry().GetContentRevision());
        const auto unavailable = batch.PrepareShared(material);
        EXPECT_NE(ordered, unavailable);
        EXPECT_TRUE(unavailable->usedFallback);
        EXPECT_FALSE(batch.UsesReplayOwner());
        EXPECT_FALSE(batch.PinForReplay());
        system.ReleaseUnsubmittedMaterialConstants();
        system.BeginFrame();
        EXPECT_FALSE(batch.ResumeForReplay(system));
    }

    TEST_F(MaterialPageDescriptorValidation, StaticReplayRejectsAbortsViewChangesAndTrackerReplacement)
    {
        const auto freeze = [&]()
        {
            system.BeginFrame();
            auto batch = std::make_unique<MaterialSystem::BindingBatch>(system);
            EXPECT_TRUE(batch->PrepareShared(material)->IsDrawable());
            EXPECT_TRUE(batch->PinForReplay());
            return batch;
        };
        auto aborted = freeze();
        system.ReleaseUnsubmittedMaterialConstants();
        system.BeginFrame();
        EXPECT_FALSE(aborted->ResumeForReplay(system));
        auto invalidated = freeze();
        Submit();
        views.InvalidateTexture(resources.GetRegistry().ResolveTextureObject(texture));
        system.BeginFrame();
        EXPECT_FALSE(invalidated->ResumeForReplay(system));
        auto changed = freeze();
        Submit();
        system.SetMaterialConstantSubmissionTracker(nullptr);
        system.SetMaterialConstantSubmissionTracker(&tracker);
        system.BeginFrame();
        EXPECT_FALSE(changed->ResumeForReplay(system));
        auto lost = freeze();
        Submit();
        system.BeginFrame();
        device.runtimeStatus = RHIDeviceRuntimeStatus::DeviceLost;
        EXPECT_FALSE(lost->ResumeForReplay(system));
        device.runtimeStatus = RHIDeviceRuntimeStatus::Ready;
    }

    TEST_F(MaterialPageDescriptorValidation, StaticReplayRejectsFallbackAndEvictingMaterials)
    {
        system.BeginFrame();
        MaterialSystem::BindingBatch suppressed(system);
        ASSERT_TRUE(suppressed.PrepareShared(material, {.allowNormalMap = false})->usedFallback);
        EXPECT_FALSE(suppressed.PinForReplay());
        MaterialSystem::BindingBatch batch(system);
        const auto first = batch.PrepareShared(material);
        ASSERT_TRUE(first->IsDrawable());
        auto graph = batch.PinForReplay();
        ASSERT_TRUE(graph);
        Submit();
        system.BeginFrame();
        auto replay = batch.ResumeForReplay(system);
        ASSERT_TRUE(replay);
        const auto revision = resources.GetRegistry().GetContentRevision();
        ASSERT_TRUE(resources.RequestRelease(material));
        ASSERT_EQ(revision, resources.GetRegistry().GetContentRevision());
        EXPECT_NE(first, batch.PrepareShared(material));
        EXPECT_FALSE(batch.UsesReplayOwner());
        EXPECT_FALSE(batch.PinForReplay());
    }

    TEST_F(MaterialPageDescriptorValidation, ReusesCompletedPhysicalPageAndPublishesFreshWrites)
    {
        device.deferFenceCompletion = true;
        system.BeginFrame();
        const auto first = Bind();
        ASSERT_TRUE(first.IsDrawable());
        ASSERT_FALSE(first.usedFallback);
        const auto firstToken = Submit();
        ASSERT_EQ(tracker.Query(firstToken), GPUCompletionStatus::Pending);

        system.BeginFrame();
        const auto second = Bind();
        ASSERT_TRUE(second.IsDrawable());
        EXPECT_NE(second.constantBuffer.Get(), first.constantBuffer.Get());
        EXPECT_NE(second.descriptorSet, first.descriptorSet);
        const auto secondToken = Submit();
        device.retainedFences[fenceIndex]->Signal(firstToken.points[0].value);
        ASSERT_EQ(tracker.Query(firstToken), GPUCompletionStatus::Completed);
        ASSERT_EQ(tracker.Query(secondToken), GPUCompletionStatus::Pending);

        system.BeginFrame();
        const auto setsBefore = device.createdDescriptorSetCount;
        const auto* page = static_cast<FakeBuffer*>(first.constantBuffer.Get());
        const auto writesBefore = page->GetCommitMappedWriteCount();
        const auto reused = Bind();
        const auto another = Bind();
        ASSERT_TRUE(reused.IsDrawable() && another.IsDrawable());
        EXPECT_EQ(reused.constantBuffer.Get(), first.constantBuffer.Get());
        EXPECT_EQ(reused.descriptorSet, first.descriptorSet);
        EXPECT_EQ(another.descriptorSet, first.descriptorSet);
        EXPECT_NE(reused.dynamicOffsets, another.dynamicOffsets);
        EXPECT_EQ(reused.descriptorRevision, first.descriptorRevision);
        EXPECT_EQ(reused.descriptorContentKey, first.descriptorContentKey);
        EXPECT_EQ(page->GetCommitMappedWriteCount(), writesBefore + 2u);
        EXPECT_EQ(device.createdDescriptorSetCount, setsBefore);
        system.ReleaseUnsubmittedMaterialConstants();
        system.BeginFrame();
        const auto retry = Bind();
        ASSERT_TRUE(retry.IsDrawable());
        EXPECT_EQ(retry.constantBuffer.Get(), first.constantBuffer.Get());
        EXPECT_NE(retry.descriptorSet, first.descriptorSet);
        device.retainedFences[fenceIndex]->Signal(secondToken.points[0].value);
        EXPECT_EQ(tracker.Query(secondToken), GPUCompletionStatus::Completed);
    }

    TEST_F(MaterialPageDescriptorValidation, ViewInvalidationRetiresOwnersBehindPendingToken)
    {
        device.deferFenceCompletion = true;
        system.BeginFrame();
        const auto first = Bind();
        ASSERT_TRUE(first.IsDrawable());
        const auto completion = Submit();
        views.InvalidateTexture(resources.GetRegistry().ResolveTextureObject(texture));
        system.BeginFrame();
        RenderRetirementQueue retirement;
        ASSERT_TRUE(retirement.Initialize(&tracker));
        system.RetireOwnerSnapshots(completion, retirement);
        const auto held = first.descriptorSet->GetRefCount();
        EXPECT_EQ(retirement.Poll(), GPUCompletionStatus::Pending);
        EXPECT_EQ(first.descriptorSet->GetRefCount(), held);
        device.retainedFences[fenceIndex]->Signal(completion.points[0].value);
        EXPECT_EQ(retirement.Poll(), GPUCompletionStatus::Completed);
        EXPECT_LT(first.descriptorSet->GetRefCount(), held);
        const auto rebuilt = Bind();
        ASSERT_TRUE(rebuilt.IsDrawable());
        EXPECT_EQ(rebuilt.constantBuffer.Get(), first.constantBuffer.Get());
        EXPECT_NE(rebuilt.descriptorSet, first.descriptorSet);
        EXPECT_EQ(rebuilt.descriptorContentKey, first.descriptorContentKey);
    }

    TEST_F(MaterialPageDescriptorValidation, RequiresSubmittedRecordingAndUnchangedTracker)
    {
        system.BeginFrame();
        const auto unsubmitted = Bind();
        ASSERT_TRUE(unsubmitted.IsDrawable());
        system.BeginFrame();
        const auto tracked = Bind();
        ASSERT_TRUE(tracked.IsDrawable());
        EXPECT_NE(tracked.descriptorSet, unsubmitted.descriptorSet);
        Submit();
        const auto standalone = Bind();
        ASSERT_TRUE(standalone.IsDrawable());
        EXPECT_NE(standalone.descriptorSet, tracked.descriptorSet);
        Submit();
        system.BeginFrame();
        const auto resumed = Bind();
        ASSERT_TRUE(resumed.IsDrawable());
        EXPECT_NE(resumed.descriptorSet, standalone.descriptorSet);
        const auto completed = Submit();
        ASSERT_EQ(tracker.Query(completed), GPUCompletionStatus::Completed);
        // Poll on the original timeline before detaching. Only a page known
        // to be free may return with the same physical buffer. Its descriptor
        // must still be invalidated when the tracker changes.
        system.BeginFrame();
        system.SetMaterialConstantSubmissionTracker(nullptr);
        system.SetMaterialConstantSubmissionTracker(&tracker);
        system.BeginFrame();
        const auto changed = Bind();
        ASSERT_TRUE(changed.IsDrawable());
        EXPECT_EQ(changed.constantBuffer.Get(), resumed.constantBuffer.Get());
        EXPECT_NE(changed.descriptorSet, resumed.descriptorSet);
        EXPECT_FALSE(system.NotifyMaterialConstantSubmission({}));
        system.BeginFrame();
        const auto rejected = Bind();
        ASSERT_TRUE(rejected.IsDrawable());
        EXPECT_NE(rejected.constantBuffer.Get(), changed.constantBuffer.Get());
        EXPECT_NE(rejected.descriptorSet, changed.descriptorSet);
    }

    TEST_F(MaterialPageDescriptorValidation, ExpiresIdleDescriptorsWithoutReusingPendingPage)
    {
        device.deferFenceCompletion = true;
        system.BeginFrame();
        const auto first = Bind();
        ASSERT_TRUE(first.IsDrawable());
        const auto firstToken = Submit();
        auto lastToken = firstToken;
        for (uint32 frame = 0; frame < 5; ++frame)
        {
            system.BeginFrame();
            lastToken = Submit();
        }
        EXPECT_EQ(tracker.Query(firstToken), GPUCompletionStatus::Pending);
        RenderRetirementQueue retirement;
        ASSERT_TRUE(retirement.Initialize(&tracker));
        system.RetireOwnerSnapshots(lastToken, retirement);
        const auto held = first.descriptorSet->GetRefCount();
        EXPECT_EQ(retirement.Poll(), GPUCompletionStatus::Pending);
        device.retainedFences[fenceIndex]->Signal(lastToken.points[0].value);
        EXPECT_EQ(retirement.Poll(), GPUCompletionStatus::Completed);
        EXPECT_LT(first.descriptorSet->GetRefCount(), held);
        system.BeginFrame();
        const auto rebuilt = Bind();
        ASSERT_TRUE(rebuilt.IsDrawable());
        EXPECT_EQ(rebuilt.constantBuffer.Get(), first.constantBuffer.Get());
        EXPECT_NE(rebuilt.descriptorSet, first.descriptorSet);
    }

    TEST_F(MaterialPageDescriptorValidation, ExcludesCustomTablesFallbackAndLostDevice)
    {
        RHIBufferDesc desc;
        desc.size = desc.stride = sizeof(MaterialGPUConstants);
        desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        desc.memoryType = RHIMemoryType::Upload;
        const auto table = device.CreateBuffer(desc);
        ASSERT_TRUE(table);
        const MaterialBindingOptions custom{.materialParameterTable = table.Get()};
        system.BeginFrame();
        const auto original = Bind();
        const auto customFirst = Bind(custom);
        const auto fallback = Bind({.allowNormalMap = false});
        ASSERT_TRUE(original.IsDrawable() && customFirst.IsDrawable() && fallback.IsDrawable());
        ASSERT_TRUE(fallback.usedFallback);
        Submit();
        system.BeginFrame();
        const auto customNext = Bind(custom);
        const auto suppressed = Bind({.allowNormalMap = false});
        ASSERT_TRUE(customNext.IsDrawable() && suppressed.IsDrawable());
        EXPECT_NE(customNext.descriptorSet, customFirst.descriptorSet);
        EXPECT_NE(suppressed.descriptorSet, fallback.descriptorSet);
        device.runtimeStatus = RHIDeviceRuntimeStatus::DeviceLost;
        EXPECT_FALSE(Bind().IsDrawable());
        device.runtimeStatus = RHIDeviceRuntimeStatus::Ready;
        const auto recovered = Bind();
        ASSERT_TRUE(recovered.IsDrawable());
        EXPECT_NE(recovered.descriptorSet, original.descriptorSet);
        ASSERT_TRUE(resources.GetRegistry().Release(texture));
        const auto missing = Bind();
        ASSERT_TRUE(missing.IsDrawable());
        EXPECT_TRUE(missing.usedFallback);
        EXPECT_NE(missing.descriptorSet, recovered.descriptorSet);
    }

    TEST(MaterialSystemValidation, TransparentSnapshotsShareImmutableResourcesAndReplaySemanticOrder)
    {
        FakeDevice device;
        RenderRuntimeTestHarness resources;
        ASSERT_TRUE(resources.Initialize(&device));
        ResourceViewCache views;
        views.Initialize(&device);
        RHIDescriptorSetLayoutRef layout(new FakeDescriptorSetLayout(true));
        RenderSubmissionTracker tracker;
        const size_t fenceIndex = device.retainedFences.size();
        ASSERT_TRUE(tracker.Initialize(&device));
        MaterialSystem system;
        ASSERT_TRUE(system.Initialize(&device, layout.Get(), &resources.GetRegistry(), &views));
        system.SetMaterialConstantSubmissionTracker(&tracker);
        auto normal = CreateTextureResource(9271u);
        ASSERT_TRUE(resources.UploadImmediate(normal.Get()));
        Resource::MaterialResource source;
        source.SetId(9272u);
        source.SetMaterialData(std::make_shared<Material>());
        ASSERT_TRUE(source.SetTexture("normal", normal));
        const auto material = resources.ResolveOrUpload(&source);
        ASSERT_TRUE(material.IsValid());

        system.BeginFrame();
        TransparentMaterialBindingSnapshot first, suppressed, again;
        ASSERT_TRUE(first.Prepare(system, material));
        ASSERT_EQ(first.binding.status, MaterialBindingStatus::Ready);
        ASSERT_TRUE(first.parameterTable);
        const auto* buffer = static_cast<FakeBuffer*>(first.constantBuffer.Get());
        const auto bytes = buffer->GetStorage();
        ASSERT_TRUE(suppressed.Prepare(system, material, {.allowNormalMap = false}));
        EXPECT_TRUE(suppressed.binding.usedFallback);
        const auto buffers = device.createdBufferCount;
        const auto descriptors = device.createdDescriptorSetCount;
        ASSERT_TRUE(again.Prepare(system, material));
        EXPECT_EQ(again.constantBuffer.Get(), first.constantBuffer.Get());
        EXPECT_EQ(again.descriptorSet.Get(), first.descriptorSet.Get());
        EXPECT_EQ(again.binding.descriptorContentKey, first.binding.descriptorContentKey);
        EXPECT_EQ(suppressed.binding.descriptorRevision, first.binding.descriptorRevision + 1U);
        EXPECT_EQ(again.binding.descriptorRevision, suppressed.binding.descriptorRevision + 1U);

        device.deferFenceCompletion = true;
        FakeCommandContext context;
        const auto point = tracker.Submit(&context);
        GPUCompletionToken token;
        ASSERT_TRUE(InsertGPUCompletionPoint(token, point));
        ASSERT_TRUE(system.NotifyMaterialConstantSubmission(token));
        system.BeginFrame();
        TransparentMaterialBindingSnapshot next;
        ASSERT_TRUE(next.Prepare(system, material));
        EXPECT_EQ(tracker.Query(token), GPUCompletionStatus::Pending);
        EXPECT_EQ(next.constantBuffer.Get(), first.constantBuffer.Get());
        EXPECT_EQ(next.descriptorSet.Get(), first.descriptorSet.Get());
        EXPECT_EQ(next.binding.descriptorRevision, again.binding.descriptorRevision);
        EXPECT_EQ(device.createdBufferCount, buffers);
        EXPECT_EQ(device.createdDescriptorSetCount, descriptors);
        EXPECT_EQ(buffer->GetCommitMappedWriteCount(), 1U);

        system.ReleaseUnsubmittedMaterialConstants();
        system.BeginFrame();
        TransparentMaterialBindingSnapshot recovered;
        ASSERT_TRUE(recovered.Prepare(system, material));
        EXPECT_NE(recovered.constantBuffer.Get(), first.constantBuffer.Get());
        EXPECT_NE(recovered.descriptorSet.Get(), first.descriptorSet.Get());
        EXPECT_EQ(recovered.binding.descriptorRevision, next.binding.descriptorRevision);
        EXPECT_FALSE(system.NotifyMaterialConstantSubmission({}));
        TransparentMaterialBindingSnapshot retry;
        ASSERT_TRUE(retry.Prepare(system, material));
        EXPECT_NE(retry.constantBuffer.Get(), recovered.constantBuffer.Get());
        EXPECT_EQ(buffer->GetStorage(), bytes);
        EXPECT_TRUE(first.descriptorSet->IsReadyForBinding(first.layout.Get()));
        ASSERT_LT(fenceIndex, device.retainedFences.size());
        device.retainedFences[fenceIndex]->Signal(point.value);
        ASSERT_EQ(tracker.Query(token), GPUCompletionStatus::Completed);
        system.Shutdown();
        EXPECT_TRUE(first.IsDrawable());
        EXPECT_TRUE(first.parameterTable);
        tracker.Shutdown();
    }

    TEST(MaterialSystemValidation, TransparentSnapshotsInvalidateViewsTablesAndUnavailableTextures)
    {
        FakeDevice device;
        RenderRuntimeTestHarness resources;
        ASSERT_TRUE(resources.Initialize(&device));
        ResourceViewCache views;
        views.Initialize(&device);
        RHIDescriptorSetLayoutRef layout(new FakeDescriptorSetLayout(true));
        MaterialSystem system;
        ASSERT_TRUE(system.Initialize(&device, layout.Get(), &resources.GetRegistry(), &views));
        auto texture = CreateTextureResource(9273u);
        ASSERT_TRUE(resources.UploadImmediate(texture.Get()));
        Resource::MaterialResource source;
        source.SetId(9274u);
        source.SetMaterialData(std::make_shared<Material>());
        ASSERT_TRUE(source.SetTexture("albedo", texture));
        const auto material = resources.ResolveOrUpload(&source);
        const auto dependency = resources.GetHandle(texture.GetId());
        ASSERT_TRUE(material.IsValid() && dependency.IsValid());
        system.BeginFrame();
        TransparentMaterialBindingSnapshot first, rebuilt;
        ASSERT_TRUE(first.Prepare(system, material));
        ASSERT_FALSE(first.binding.usedFallback);
        views.InvalidateTexture(resources.GetRegistry().ResolveTextureObject(dependency));
        device.bufferCommitSucceeds = false;
        EXPECT_FALSE(rebuilt.Prepare(system, material));
        EXPECT_FALSE(rebuilt.IsDrawable());
        device.bufferCommitSucceeds = true;
        ASSERT_TRUE(rebuilt.Prepare(system, material));
        EXPECT_NE(first.descriptorSet.Get(), rebuilt.descriptorSet.Get());
        EXPECT_NE(first.constantBuffer.Get(), rebuilt.constantBuffer.Get());
        EXPECT_EQ(first.binding.descriptorRevision, rebuilt.binding.descriptorRevision);

        RHIBufferDesc tableDesc;
        tableDesc.size = tableDesc.stride = sizeof(MaterialGPUConstants);
        tableDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        tableDesc.memoryType = RHIMemoryType::Upload;
        auto table = device.CreateBuffer(tableDesc);
        const MaterialBindingOptions custom{.materialParameterTable = table.Get()};
        TransparentMaterialBindingSnapshot customA, customB;
        ASSERT_TRUE(customA.Prepare(system, material, custom));
        ASSERT_TRUE(customB.Prepare(system, material, custom));
        EXPECT_EQ(customA.parameterTable.Get(), table.Get());
        EXPECT_NE(customA.descriptorSet.Get(), customB.descriptorSet.Get());
        EXPECT_NE(customA.descriptorSet.Get(), rebuilt.descriptorSet.Get());

        TransparentMaterialBindingSnapshot restored, lost, retry;
        ASSERT_TRUE(restored.Prepare(system, material));
        device.runtimeStatus = RHIDeviceRuntimeStatus::DeviceLost;
        EXPECT_FALSE(lost.Prepare(system, material));
        device.runtimeStatus = RHIDeviceRuntimeStatus::Ready;
        ASSERT_TRUE(retry.Prepare(system, material));
        EXPECT_NE(retry.constantBuffer.Get(), restored.constantBuffer.Get());
        ASSERT_TRUE(resources.GetRegistry().Release(dependency));
        TransparentMaterialBindingSnapshot fallback, fallbackAgain;
        ASSERT_TRUE(fallback.Prepare(system, material));
        ASSERT_TRUE(fallbackAgain.Prepare(system, material));
        EXPECT_TRUE(fallback.binding.usedFallback);
        EXPECT_NE(fallback.descriptorSet.Get(), fallbackAgain.descriptorSet.Get());
        EXPECT_NE(fallback.binding.descriptorContentKey, retry.binding.descriptorContentKey);
        EXPECT_EQ(fallback.binding.descriptorRevision, fallbackAgain.binding.descriptorRevision);
        EXPECT_TRUE(first.IsDrawable());
    }

    TEST(MaterialSystemValidation, BindingBatchInvalidatesViewsDependenciesAndRetiredPageEpoch)
    {
        FakeDevice device;
        RenderRuntimeTestHarness resources;
        ASSERT_TRUE(resources.Initialize(&device));
        ResourceViewCache viewCache;
        viewCache.Initialize(&device);
        FakeDescriptorSetLayout layout(true);
        MaterialSystem system;
        ASSERT_TRUE(system.Initialize(&device, &layout, &resources.GetRegistry(), &viewCache));

        auto texture = CreateTextureResource(9251u);
        ASSERT_TRUE(resources.UploadImmediate(texture.Get()));
        Resource::MaterialResource source;
        source.SetId(9252u);
        source.SetMaterialData(std::make_shared<Material>());
        ASSERT_TRUE(source.SetTexture("albedo", texture));
        const auto material = resources.ResolveOrUpload(&source);
        ASSERT_TRUE(material.IsValid());
        const auto textureHandle = resources.GetHandle(texture.GetId());
        ASSERT_TRUE(textureHandle.IsValid());

        MaterialSystem::BindingBatch batch(system);
        const auto original = batch.Prepare(material);
        ASSERT_TRUE(original.IsDrawable());
        const auto initialHits = viewCache.GetStats().cacheHits;
        EXPECT_EQ(original.dynamicOffsets, batch.Prepare(material).dynamicOffsets);
        EXPECT_EQ(initialHits, viewCache.GetStats().cacheHits);

        // A new submission needs a fresh view-use stamp even if the resource
        // and descriptor are unchanged. Repeated draws need only one touch.
        GPUCompletionToken token;
        ASSERT_TRUE(InsertGPUCompletionPoint(token, {GPUQueueDomain::Graphics, 1}));
        viewCache.NotifySubmission(token);
        EXPECT_EQ(original.dynamicOffsets, batch.Prepare(material).dynamicOffsets);
        EXPECT_EQ(initialHits + 1, viewCache.GetStats().cacheHits);
        EXPECT_EQ(original.dynamicOffsets, batch.Prepare(material).dynamicOffsets);
        EXPECT_EQ(initialHits + 1, viewCache.GetStats().cacheHits);
        auto* textureObject = resources.GetRegistry().ResolveTextureObject(textureHandle);
        ASSERT_NE(textureObject, nullptr);
        viewCache.InvalidateTexture(textureObject);
        const auto rebuilt = batch.Prepare(material);
        ASSERT_TRUE(rebuilt.IsDrawable());
        EXPECT_NE(original.descriptorSet, rebuilt.descriptorSet);
        EXPECT_NE(original.dynamicOffsets, rebuilt.dynamicOffsets);
        EXPECT_EQ(original.descriptorContentKey, rebuilt.descriptorContentKey);
        EXPECT_EQ(original.descriptorRevision, rebuilt.descriptorRevision);

        const auto revision = resources.GetRegistry().GetContentRevision();
        ASSERT_TRUE(resources.RequestRelease(textureHandle));
        ASSERT_EQ(revision, resources.GetRegistry().GetContentRevision());
        EXPECT_EQ(RenderResourcePublicState::Evicting, resources.GetResourceState(texture.GetId()));
        EXPECT_EQ(MaterialBindingStatus::Fallback, batch.Prepare(material).status);
        ASSERT_TRUE(resources.GetRegistry().Release(textureHandle));
        const auto fallback = batch.Prepare(material);
        const auto fallbackRetry = batch.Prepare(material);
        ASSERT_TRUE(fallback.IsDrawable());
        ASSERT_TRUE(fallbackRetry.IsDrawable());
        EXPECT_EQ(fallback.status, MaterialBindingStatus::Fallback);
        EXPECT_EQ(fallbackRetry.status, MaterialBindingStatus::Fallback);
        EXPECT_NE(fallback.descriptorContentKey, original.descriptorContentKey);
        EXPECT_NE(fallback.dynamicOffsets, fallbackRetry.dynamicOffsets);

        Resource::MaterialResource noTextures;
        noTextures.SetId(9253u);
        noTextures.SetMaterialData(std::make_shared<Material>());
        const auto plain = resources.ResolveOrUpload(&noTextures);
        ASSERT_TRUE(plain.IsValid());
        const auto preAbort = batch.Prepare(plain);
        ASSERT_TRUE(preAbort.IsDrawable());
        EXPECT_EQ(preAbort.dynamicOffsets, batch.Prepare(plain).dynamicOffsets);
        system.ReleaseUnsubmittedMaterialConstants();
        system.BeginFrame();
        const auto postAbort = batch.Prepare(plain);
        const auto postAbortAgain = batch.Prepare(plain);
        ASSERT_TRUE(postAbort.IsDrawable());
        ASSERT_TRUE(postAbortAgain.IsDrawable());
        EXPECT_NE(postAbort.descriptorSet, preAbort.descriptorSet);
        EXPECT_NE(postAbort.dynamicOffsets, postAbortAgain.dynamicOffsets);
        EXPECT_EQ(original.descriptorSetRef.Get(), original.descriptorSet);
        EXPECT_NE(original.constantBuffer.Get(), nullptr);
    }

    TEST(MaterialSystemValidation,
         RasterMaterialSemanticKeyUsesActualResolvedTextureAndCanonicalConstants)
    {
        const auto makeReadyKey = [](
                                      Resource::ResourceId textureId,
                                      float32 roughness,
                                      float32 metallic,
                                      bool reserveUnrelatedTexture) -> uint64
        {
            FakeDevice device;
            RenderRuntimeTestHarness resources;
            if (!resources.Initialize(&device))
            {
                return 0;
            }
            ResourceViewCache viewCache;
            viewCache.Initialize(&device);
            FakeDescriptorSetLayout layout;
            MaterialSystem system;
            if (!system.Initialize(&device, &layout, &resources.GetRegistry()))
            {
                viewCache.Shutdown();
                resources.Shutdown();
                return 0;
            }
            if (reserveUnrelatedTexture)
            {
                auto unrelated = CreateTextureResource(9991u);
                if (!resources.UploadImmediate(unrelated.Get()))
                {
                    system.Shutdown();
                    viewCache.Shutdown();
                    resources.Shutdown();
                    return 0;
                }
            }
            auto texture = CreateTextureResource(textureId);
            auto materialData = std::make_shared<Material>("RasterSemanticMaterial");
            materialData->SetRoughnessFactor(roughness);
            materialData->SetMetallicFactor(metallic);
            Resource::MaterialResource material;
            material.SetId(9201u);
            material.SetName("RasterSemanticMaterial");
            material.SetMaterialData(materialData);
            material.SetTexture("albedo", texture);
            uint64 key = 0;
            if (resources.UploadImmediate(texture.Get()))
            {
                const MaterialBindingResult binding =
                    system.PrepareMaterialBinding(
                        resources.ResolveOrUpload(&material), &viewCache);
                if (binding.IsDrawable())
                {
                    key = binding.descriptorContentKey;
                }
            }
            system.Shutdown();
            viewCache.Shutdown();
            resources.Shutdown();
            return key;
        };

        // Independently allocated handles (and shifted physical slots) with
        // the same AssetIds must yield the same post-resolution evidence.
        const uint64 baseline = makeReadyKey(9202u, 0.25f, 0.0f, false);
        const uint64 sameAssetsDifferentAllocation =
            makeReadyKey(9202u, 0.25f, -0.0f, true);
        const uint64 changedTexture = makeReadyKey(9203u, 0.25f, 0.0f, true);
        const uint64 changedConstants = makeReadyKey(9202u, 0.75f, 0.0f, true);
        ASSERT_NE(0u, baseline);
        EXPECT_EQ(baseline, sameAssetsDifferentAllocation);
        EXPECT_NE(baseline, changedTexture);
        EXPECT_NE(baseline, changedConstants);
    }

    TEST(MaterialSystemValidation,
         InstanceBindingKeyUsesStableTextureAssetIdentity)
    {
        const auto makeBindingKey = [](
                                        Resource::ResourceId textureId,
                                        bool reserveUnrelatedTexture)
            -> MaterialInstanceBindingKey
        {
            FakeDevice device;
            RenderRuntimeTestHarness resources;
            if (!resources.Initialize(&device))
            {
                return {};
            }
            FakeDescriptorSetLayout layout;
            MaterialSystem system;
            if (!system.Initialize(&device, &layout, &resources.GetRegistry()))
            {
                resources.Shutdown();
                return {};
            }
            if (reserveUnrelatedTexture)
            {
                auto unrelated = CreateTextureResource(9992u);
                if (!resources.UploadImmediate(unrelated.Get()))
                {
                    system.Shutdown();
                    resources.Shutdown();
                    return {};
                }
            }

            auto texture = CreateTextureResource(textureId);
            Resource::MaterialResource material;
            material.SetId(9204u);
            material.SetName("StableInstanceBindingMaterial");
            material.SetMaterialData(
                std::make_shared<Material>("StableInstanceBindingMaterial"));
            material.SetTexture("albedo", texture);

            MaterialInstanceBindingKey key;
            if (resources.UploadImmediate(texture.Get()))
            {
                key = system.ResolveInstanceBindingKey(
                    resources.ResolveOrUpload(&material));
            }
            system.Shutdown();
            resources.Shutdown();
            return key;
        };

        const MaterialInstanceBindingKey baseline =
            makeBindingKey(9205u, false);
        const MaterialInstanceBindingKey sameAssetDifferentAllocation =
            makeBindingKey(9205u, true);
        const MaterialInstanceBindingKey changedTexture =
            makeBindingKey(9206u, true);

        ASSERT_TRUE(baseline.parameterTableCompatible);
        EXPECT_EQ(baseline, sameAssetDifferentAllocation);
        EXPECT_NE(baseline, changedTexture);
    }

    TEST(MaterialSystemValidation,
         RasterMaterialSemanticKeyCanonicalizesResolvedNormalFallbacks)
    {
        const auto makeNormalKey = [](
                                       Resource::ResourceId textureId,
                                       float32 normalScale,
                                       float32 normalRotation,
                                       bool allowNormalMap) -> uint64
        {
            FakeDevice device;
            RenderRuntimeTestHarness resources;
            if (!resources.Initialize(&device))
            {
                return 0;
            }
            ResourceViewCache viewCache;
            viewCache.Initialize(&device);
            FakeDescriptorSetLayout layout;
            MaterialSystem system;
            if (!system.Initialize(&device, &layout, &resources.GetRegistry()))
            {
                viewCache.Shutdown();
                resources.Shutdown();
                return 0;
            }
            auto texture = CreateTextureResource(textureId);
            auto materialData = std::make_shared<Material>("RasterNormalSemantic");
            materialData->SetNormalScale(normalScale);
            Resource::MaterialResource material;
            material.SetId(9301u);
            material.SetName("RasterNormalSemantic");
            material.SetMaterialData(materialData);
            material.SetTexture("normal", texture);
            MaterialDefinition definition = material.GetMaterialDefinition();
            const auto normalSlot = std::find_if(
                definition.textureSlots.begin(),
                definition.textureSlots.end(),
                [](const MaterialTextureSlotDefinition& slot)
                {
                    return slot.slot == MaterialTextureSlot::Normal;
                });
            if (normalSlot == definition.textureSlots.end())
            {
                system.Shutdown();
                viewCache.Shutdown();
                resources.Shutdown();
                return 0;
            }
            normalSlot->rotation = normalRotation;
            if (!material.SetMaterialDefinition(definition))
            {
                system.Shutdown();
                viewCache.Shutdown();
                resources.Shutdown();
                return 0;
            }
            MaterialBindingOptions options;
            options.allowNormalMap = allowNormalMap;
            uint64 key = 0;
            if (resources.UploadImmediate(texture.Get()))
            {
                const MaterialBindingResult binding =
                    system.PrepareMaterialBinding(
                        resources.ResolveOrUpload(&material), &viewCache,
                        options);
                if (binding.IsDrawable())
                {
                    key = binding.descriptorContentKey;
                }
            }
            system.Shutdown();
            viewCache.Shutdown();
            resources.Shutdown();
            return key;
        };

        const uint64 disabledFirst =
            makeNormalKey(9302u, 0.25f, 0.0f, false);
        const uint64 disabledChanged =
            makeNormalKey(9302u, 2.0f, 0.75f, false);
        const uint64 enabledFirst =
            makeNormalKey(9302u, 0.25f, 0.0f, true);
        const uint64 enabledChanged =
            makeNormalKey(9302u, 0.25f, 0.75f, true);
        ASSERT_NE(0u, disabledFirst);
        ASSERT_NE(0u, enabledFirst);
        EXPECT_EQ(disabledFirst, disabledChanged);
        EXPECT_NE(enabledFirst, enabledChanged);
    }

    TEST(MaterialSystemValidation, MaterialBindingDoesNotReportFallbackForOmittedNormalTextureWhenNormalMapsDisabled)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);

        ResourceViewCache viewCache;
        viewCache.Initialize(&device);

        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(&device, &materialLayout, &gpuResources.GetRegistry()));

        Resource::MaterialResource materialResource;
        materialResource.SetId(222);
        materialResource.SetName("OmittedNormalMaterialResource");
        materialResource.SetMaterialData(std::make_shared<Material>("OmittedNormalMaterialResource"));

        MaterialBindingOptions options;
        options.allowNormalMap = false;
        const MaterialBindingResult result =
            materialSystem.PrepareMaterialBinding(gpuResources.ResolveOrUpload(&materialResource), &viewCache, options);
        const uint32 normalFlag = static_cast<uint32>(MaterialTextureFlags::HasNormal);

        EXPECT_EQ(MaterialBindingStatus::Ready, result.status);
        EXPECT_TRUE(result.IsDrawable());
        EXPECT_FALSE(result.usedFallback);
        EXPECT_EQ(0u, result.textureFlags & normalFlag);
        EXPECT_EQ(0u, result.fallbackTextureFlags & normalFlag);

        materialSystem.Shutdown();
        viewCache.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation,
         RasterMaterialSemanticKeyUsesStableFallbackTokensForDefaultResources)
    {
        const auto makeFallbackKey = [](Resource::ResourceId textureId,
                                        bool bindDefaultTexture) -> uint64
        {
            FakeDevice device;
            RenderRuntimeTestHarness resources;
            if (!resources.Initialize(&device))
            {
                return 0;
            }
            ResourceViewCache viewCache;
            viewCache.Initialize(&device);
            FakeDescriptorSetLayout layout;
            MaterialSystem system;
            if (!system.Initialize(&device, &layout, &resources.GetRegistry()))
            {
                viewCache.Shutdown();
                resources.Shutdown();
                return 0;
            }
            Resource::MaterialResource material;
            material.SetId(9401u);
            material.SetName("RasterFallbackSemantic");
            material.SetMaterialData(
                std::make_shared<Material>("RasterFallbackSemantic"));
            Resource::TextureHandle texture;
            if (bindDefaultTexture)
            {
                texture = CreateTextureResource(textureId);
                texture->MarkDefaultFallback("semantic default");
                if (!resources.UploadImmediate(texture.Get()))
                {
                    system.Shutdown();
                    viewCache.Shutdown();
                    resources.Shutdown();
                    return 0;
                }
                material.SetTexture("albedo", texture);
            }
            const MaterialBindingResult binding = system.PrepareMaterialBinding(
                resources.ResolveOrUpload(&material), &viewCache);
            const uint64 key = binding.IsDrawable()
                ? binding.descriptorContentKey : 0;
            system.Shutdown();
            viewCache.Shutdown();
            resources.Shutdown();
            return key;
        };

        const uint64 firstDefault = makeFallbackKey(9402u, true);
        const uint64 replacementDefault = makeFallbackKey(9403u, true);
        const uint64 omitted = makeFallbackKey(0u, false);
        ASSERT_NE(0u, firstDefault);
        EXPECT_EQ(firstDefault, replacementDefault);
        EXPECT_EQ(firstDefault, omitted);
    }

    TEST(MaterialSystemValidation, MaterialBindingDefaultFallbackTextureDoesNotSetTextureFlag)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);

        ResourceViewCache viewCache;
        viewCache.Initialize(&device);

        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(&device, &materialLayout, &gpuResources.GetRegistry()));

        auto fallbackTexture = CreateTextureResource(307);
        fallbackTexture->MarkDefaultFallback("test default fallback");
        gpuResources.UploadImmediate(fallbackTexture.Get());
        ASSERT_TRUE(gpuResources.IsGPUReady(fallbackTexture.GetId()));

        Resource::MaterialResource fallbackMaterial;
        fallbackMaterial.SetId(203);
        fallbackMaterial.SetName("FallbackTextureMaterialResource");
        fallbackMaterial.SetMaterialData(std::make_shared<Material>("FallbackTextureMaterialResource"));
        fallbackMaterial.SetTexture("albedo", fallbackTexture);

        const MaterialBindingResult fallbackResult =
            materialSystem.PrepareMaterialBinding(gpuResources.ResolveOrUpload(&fallbackMaterial), &viewCache);

        EXPECT_EQ(MaterialBindingStatus::Fallback, fallbackResult.status);
        EXPECT_TRUE(fallbackResult.IsDrawable());
        EXPECT_TRUE(fallbackResult.usedFallback);
        EXPECT_EQ(0u, fallbackResult.textureFlags & static_cast<uint32>(MaterialTextureFlags::HasBaseColor));
        EXPECT_EQ(static_cast<uint32>(MaterialTextureFlags::HasBaseColor),
                  fallbackResult.fallbackTextureFlags & static_cast<uint32>(MaterialTextureFlags::HasBaseColor));

        Resource::MaterialResource omittedTextureMaterial;
        omittedTextureMaterial.SetId(204);
        omittedTextureMaterial.SetName("OmittedTextureMaterialResource");
        omittedTextureMaterial.SetMaterialData(std::make_shared<Material>("OmittedTextureMaterialResource"));

        const MaterialBindingResult omittedResult =
            materialSystem.PrepareMaterialBinding(gpuResources.ResolveOrUpload(&omittedTextureMaterial), &viewCache);

        EXPECT_EQ(MaterialBindingStatus::Ready, omittedResult.status);
        EXPECT_TRUE(omittedResult.IsDrawable());
        EXPECT_FALSE(omittedResult.usedFallback);
        EXPECT_EQ(0u, omittedResult.textureFlags);
        EXPECT_EQ(0u, omittedResult.fallbackTextureFlags);

        materialSystem.Shutdown();
        viewCache.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialBindingNonResidentTextureReportsFallback)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);

        ResourceViewCache viewCache;
        viewCache.Initialize(&device);

        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(&device, &materialLayout, &gpuResources.GetRegistry()));

        auto texture = CreateTextureResource(307);
        Resource::MaterialResource materialResource;
        ConfigureMaterialWithAlbedo(materialResource, texture);

        const MaterialBindingResult result = materialSystem.PrepareMaterialBinding(gpuResources.ResolveOrUpload(&materialResource), &viewCache);

        EXPECT_EQ(MaterialBindingStatus::Fallback, result.status);
        EXPECT_TRUE(result.IsDrawable());
        EXPECT_TRUE(result.usedFallback);
        EXPECT_TRUE(Contains(result.message, "fallback"));

        materialSystem.Shutdown();
        viewCache.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, UpdateMaterialConstantsReportsFallbackSuccessAndErrorFailure)
    {
        {
            FakeDevice device;
            RenderRuntimeTestHarness gpuResources;
            gpuResources.Initialize(&device);

            FakeDescriptorSetLayout materialLayout;
            MaterialSystem materialSystem;
            ASSERT_TRUE(materialSystem.Initialize(&device, &materialLayout, &gpuResources.GetRegistry()));

            EXPECT_TRUE(materialSystem.PrepareMaterialBinding({}, nullptr).IsDrawable());
            EXPECT_EQ(MaterialBindingStatus::Fallback, materialSystem.GetLastBindingResult().status);
            EXPECT_TRUE(materialSystem.GetLastBindingResult().constantsUpdated);

            materialSystem.Shutdown();
            gpuResources.Shutdown();
        }

        {
            FakeDevice device;
            device.bufferMapSucceeds = false;

            RenderRuntimeTestHarness gpuResources;
            gpuResources.Initialize(&device);

            FakeDescriptorSetLayout materialLayout;
            MaterialSystem materialSystem;
            ASSERT_TRUE(materialSystem.Initialize(&device, &materialLayout, &gpuResources.GetRegistry()));

            EXPECT_FALSE(materialSystem.PrepareMaterialBinding({}, nullptr).IsDrawable());
            EXPECT_EQ(MaterialBindingStatus::Error, materialSystem.GetLastBindingResult().status);
            EXPECT_FALSE(materialSystem.GetLastBindingResult().constantsUpdated);

            materialSystem.Shutdown();
            gpuResources.Shutdown();
        }

        {
            MaterialSystem materialSystem;

            EXPECT_FALSE(materialSystem.PrepareMaterialBinding({}, nullptr).IsDrawable());
            EXPECT_EQ(MaterialBindingStatus::NotInitialized, materialSystem.GetLastBindingResult().status);
        }
    }

    TEST(MaterialSystemValidation,
         MappedWriteCommitFailuresDoNotPublishMaterialStateAndRetriesSucceed)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        ASSERT_TRUE(gpuResources.Initialize(&device));
        RHIDescriptorSetLayoutRef materialLayout(
            new FakeDescriptorSetLayout());
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(
            &device, materialLayout.Get(), &gpuResources.GetRegistry()));

        auto materialData = std::make_shared<Material>("CommitFailureMaterial");
        materialData->SetBaseColor(Vec4(0.2f, 0.3f, 0.4f, 1.0f));
        Resource::MaterialResource resource;
        resource.SetId(901);
        resource.SetName("CommitFailureMaterial");
        resource.SetMaterialData(materialData);
        const RenderResourceHandle material = gpuResources.ResolveOrUpload(&resource);
        ASSERT_TRUE(material.IsValid());

        const MaterialBindingResult committedPage =
            materialSystem.PrepareMaterialBinding(material, nullptr);
        ASSERT_TRUE(committedPage.IsDrawable());
        ASSERT_TRUE(committedPage.constantBuffer);
        FakeBuffer* const page =
            static_cast<FakeBuffer*>(committedPage.constantBuffer.Get());
        ASSERT_NE(nullptr, page);
        const uint32 descriptorsBeforePageFailure = device.createdDescriptorSetCount;
        page->SetCommitSucceeds(false);
        const MaterialBindingResult pageFailure =
            materialSystem.PrepareMaterialBinding(material, nullptr);
        EXPECT_EQ(MaterialBindingStatus::Error, pageFailure.status);
        EXPECT_FALSE(pageFailure.IsDrawable());
        EXPECT_FALSE(pageFailure.constantsUpdated);
        EXPECT_EQ(nullptr, pageFailure.descriptorSet);
        EXPECT_FALSE(pageFailure.constantBuffer);
        EXPECT_FALSE(pageFailure.descriptorSetRef);
        EXPECT_EQ(descriptorsBeforePageFailure, device.createdDescriptorSetCount);
        EXPECT_TRUE(committedPage.IsDrawable());

        // The failed page is quarantined; retrying allocates a fresh page and
        // must not reinterpret the failed bytes as a successful update.
        page->SetCommitSucceeds(true);
        const MaterialBindingResult pageRetry =
            materialSystem.PrepareMaterialBinding(material, nullptr);
        EXPECT_TRUE(pageRetry.IsDrawable());
        EXPECT_TRUE(pageRetry.constantsUpdated);
        EXPECT_NE(nullptr, pageRetry.descriptorSet);
        ASSERT_TRUE(pageRetry.constantBuffer);
        EXPECT_NE(page, pageRetry.constantBuffer.Get());

        const std::array requests = {
            MaterialParameterTableEntryRequest{material, true}};
        MaterialParameterTableSnapshot committedTable;
        ASSERT_TRUE(materialSystem.CreateMaterialParameterTableSnapshot(
            requests, nullptr, committedTable));
        ASSERT_TRUE(committedTable.IsValid());
        const RHIBufferRef committedTableBuffer = committedTable.buffer;
        ASSERT_EQ(committedTable.slotCount,
                  committedTable.rasterMaterialSemanticKeysBySlot.size());
        ASSERT_LT(material.slot,
                  committedTable.rasterMaterialSemanticKeysBySlot.size());
        EXPECT_NE(0u,
                  committedTable.rasterMaterialSemanticKeysBySlot[
                      material.slot]);

        device.bufferCommitSucceeds = false;
        MaterialParameterTableSnapshot failedTable;
        EXPECT_FALSE(materialSystem.CreateMaterialParameterTableSnapshot(
            requests, nullptr, failedTable));
        EXPECT_FALSE(failedTable.IsValid());
        EXPECT_FALSE(failedTable.buffer);
        EXPECT_TRUE(failedTable.rasterMaterialSemanticKeysBySlot.empty());
        EXPECT_TRUE(committedTable.IsValid());
        EXPECT_EQ(committedTableBuffer.Get(), committedTable.buffer.Get());

        device.bufferCommitSucceeds = true;
        MaterialParameterTableSnapshot retriedTable;
        ASSERT_TRUE(materialSystem.CreateMaterialParameterTableSnapshot(
            requests, nullptr, retriedTable));
        EXPECT_TRUE(retriedTable.IsValid());
        EXPECT_NE(committedTable.buffer.Get(), retriedTable.buffer.Get());
        ASSERT_EQ(retriedTable.slotCount,
                  retriedTable.rasterMaterialSemanticKeysBySlot.size());
        EXPECT_EQ(committedTable.rasterMaterialSemanticKeysBySlot,
                  retriedTable.rasterMaterialSemanticKeysBySlot);

        MaterialBindingSnapshot committedSnapshot;
        ASSERT_TRUE(materialSystem.CreateMaterialBindingSnapshot(
            material, nullptr, {}, committedSnapshot));
        ASSERT_TRUE(committedSnapshot.IsDrawable());
        const RHIBufferRef committedSnapshotBuffer = committedSnapshot.constantBuffer;

        const uint32 descriptorsBeforeSnapshotFailure =
            device.createdDescriptorSetCount;
        device.bufferCommitSucceeds = false;
        MaterialBindingSnapshot failedSnapshot;
        EXPECT_FALSE(materialSystem.CreateMaterialBindingSnapshot(
            material, nullptr, {}, failedSnapshot));
        EXPECT_FALSE(failedSnapshot.IsDrawable());
        EXPECT_FALSE(failedSnapshot.constantBuffer);
        EXPECT_FALSE(failedSnapshot.descriptorSet);
        EXPECT_EQ(descriptorsBeforeSnapshotFailure,
                  device.createdDescriptorSetCount);
        EXPECT_TRUE(committedSnapshot.IsDrawable());
        EXPECT_EQ(committedSnapshotBuffer.Get(),
                  committedSnapshot.constantBuffer.Get());

        device.bufferCommitSucceeds = true;
        MaterialBindingSnapshot retriedSnapshot;
        ASSERT_TRUE(materialSystem.CreateMaterialBindingSnapshot(
            material, nullptr, {}, retriedSnapshot));
        EXPECT_TRUE(retriedSnapshot.IsDrawable());
        EXPECT_NE(committedSnapshot.constantBuffer.Get(),
                  retriedSnapshot.constantBuffer.Get());

        materialSystem.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialSetUsesResidentTextureViewForAlbedo)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);

        ResourceViewCache viewCache;
        viewCache.Initialize(&device);

        FakeDescriptorSetLayout materialSetLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(&device, &materialSetLayout, &gpuResources.GetRegistry()));

        Resource::TextureHandle albedo = CreateTextureResource(301);
        gpuResources.UploadImmediate(albedo.Get());
        ASSERT_EQ(RenderResourcePublicState::GPUReady, gpuResources.GetResourceState(albedo.GetId()));

        Resource::MaterialResource materialResource;
        ConfigureMaterialWithAlbedo(materialResource, albedo);
        RHIDescriptorSet* descriptorSet = materialSystem.PrepareMaterialBinding(gpuResources.ResolveOrUpload(&materialResource), &viewCache).descriptorSet;

        ASSERT_NE(nullptr, descriptorSet);
        ASSERT_NE(materialSystem.GetDefaultMaterialSet(), descriptorSet);

        const RHIDescriptorBinding* albedoBinding = FindBinding(
            descriptorSet,
            GetMaterialTextureDescriptorBinding(MaterialUploadTextureSlot::BaseColor));
        ASSERT_NE(nullptr, albedoBinding);
        ASSERT_NE(nullptr, albedoBinding->textureView);
        EXPECT_EQ(gpuResources.GetTexture(albedo.GetId()), albedoBinding->textureView->GetTexture());

        const RHIDescriptorBinding* normalBinding = FindBinding(
            descriptorSet,
            GetMaterialTextureDescriptorBinding(MaterialUploadTextureSlot::Normal));
        ASSERT_NE(nullptr, normalBinding);
        ASSERT_NE(nullptr, normalBinding->textureView);
        EXPECT_NE(albedoBinding->textureView, normalBinding->textureView);

        const RHIDescriptorBinding* samplerBinding = FindBinding(
            descriptorSet,
            GetMaterialSamplerDescriptorBinding(MaterialUploadTextureSlot::BaseColor));
        ASSERT_NE(nullptr, samplerBinding);
        EXPECT_NE(nullptr, samplerBinding->sampler);
        EXPECT_EQ(nullptr, samplerBinding->textureView);

        materialSystem.Shutdown();
        viewCache.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialSetUsesCookedBlockCompressedTextureViews)
    {
        ScopedTempFiles tempFiles;
        const std::filesystem::path albedoPath = tempFiles.Track(WriteCookedTextureArtifact(
            "rvx_material_system_cooked_bc1_albedo",
            Resource::TextureFormat::BC1,
            Resource::TextureUsage::Color,
            true,
            std::vector<uint8>(8, 0x11)));
        const std::filesystem::path metallicRoughnessPath = tempFiles.Track(WriteCookedTextureArtifact(
            "rvx_material_system_cooked_bc3_metallic_roughness",
            Resource::TextureFormat::BC3,
            Resource::TextureUsage::Data,
            false,
            std::vector<uint8>(16, 0x22)));
        const std::filesystem::path normalPath = tempFiles.Track(WriteCookedTextureArtifact(
            "rvx_material_system_cooked_bc5_normal",
            Resource::TextureFormat::BC5,
            Resource::TextureUsage::Normal,
            false,
            std::vector<uint8>(16, 0x33)));

        std::string loadError;
        Resource::TextureHandle albedo =
            PrepareCookedTexture(albedoPath, loadError);
        ASSERT_TRUE(albedo) << loadError;
        Resource::TextureHandle metallicRoughness =
            PrepareCookedTexture(metallicRoughnessPath, loadError);
        ASSERT_TRUE(metallicRoughness) << loadError;
        Resource::TextureHandle normal =
            PrepareCookedTexture(normalPath, loadError);
        ASSERT_TRUE(normal) << loadError;
        const Resource::TextureHandle clearcoatNormal = CreateTextureResource(
            9123, Resource::TextureFormat::RGBA8, {128, 128, 255, 255});

        EXPECT_EQ(Resource::TextureFormat::BC1, albedo->GetFormat());
        EXPECT_TRUE(albedo->IsSRGB());
        EXPECT_EQ(Resource::TextureFormat::BC3, metallicRoughness->GetFormat());
        EXPECT_FALSE(metallicRoughness->IsSRGB());
        EXPECT_EQ(Resource::TextureFormat::BC5, normal->GetFormat());
        EXPECT_EQ(Resource::TextureUsage::Normal, normal->GetUsage());

        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);

        ResourceViewCache viewCache;
        viewCache.Initialize(&device);

        FakeDescriptorSetLayout materialSetLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(&device, &materialSetLayout, &gpuResources.GetRegistry()));

        gpuResources.UploadImmediate(albedo.Get());
        gpuResources.UploadImmediate(metallicRoughness.Get());
        gpuResources.UploadImmediate(normal.Get());
        gpuResources.UploadImmediate(clearcoatNormal.Get());
        ASSERT_EQ(RenderResourcePublicState::GPUReady, gpuResources.GetResourceState(albedo.GetId()));
        ASSERT_EQ(RenderResourcePublicState::GPUReady, gpuResources.GetResourceState(metallicRoughness.GetId()));
        ASSERT_EQ(RenderResourcePublicState::GPUReady, gpuResources.GetResourceState(normal.GetId()));
        ASSERT_EQ(RenderResourcePublicState::GPUReady,
                  gpuResources.GetResourceState(clearcoatNormal.GetId()));

        Resource::MaterialResource materialResource;
        materialResource.SetId(223);
        materialResource.SetName("CookedBlockCompressedMaterialResource");
        auto material = std::make_shared<Material>("CookedBlockCompressedMaterialResource");
        material->SetClearcoatFactor(1.0f);
        materialResource.SetMaterialData(material);
        materialResource.SetTexture("albedo", albedo);
        materialResource.SetTexture("metallic_roughness", metallicRoughness);
        materialResource.SetTexture("normal", normal);
        ASSERT_TRUE(materialResource.SetTexture("clearcoat_normal", clearcoatNormal));

        std::string definitionError;
        ASSERT_TRUE(ValidateMaterialDefinition(
            materialResource.GetMaterialDefinition(), definitionError)) << definitionError;
        const RenderResourceHandle materialHandle = gpuResources.ResolveOrUpload(&materialResource);
        ASSERT_TRUE(materialHandle.IsValid());
        const MaterialBindingResult result =
            materialSystem.PrepareMaterialBinding(materialHandle, &viewCache);

        ASSERT_EQ(MaterialBindingStatus::Ready, result.status) << result.message;
        ASSERT_NE(nullptr, result.descriptorSet);
        EXPECT_FALSE(result.usedFallback);
        const uint32 expectedFlags =
            static_cast<uint32>(MaterialTextureFlags::HasBaseColor) |
            static_cast<uint32>(MaterialTextureFlags::HasNormal) |
            static_cast<uint32>(MaterialTextureFlags::HasMetallicRoughness) |
            static_cast<uint32>(MaterialTextureFlags::HasClearcoatNormal);
        EXPECT_EQ(expectedFlags, result.textureFlags);
        EXPECT_EQ(0u, result.fallbackTextureFlags);

        const RHIDescriptorBinding* albedoBinding = FindBinding(result.descriptorSet, 1);
        const RHIDescriptorBinding* normalBinding = FindBinding(result.descriptorSet, 2);
        const RHIDescriptorBinding* metallicRoughnessBinding = FindBinding(result.descriptorSet, 3);
        const RHIDescriptorBinding* clearcoatNormalBinding = FindBinding(
            result.descriptorSet,
            GetMaterialTextureDescriptorBinding(MaterialUploadTextureSlot::ClearcoatNormal));
        ASSERT_NE(nullptr, albedoBinding);
        ASSERT_NE(nullptr, normalBinding);
        ASSERT_NE(nullptr, metallicRoughnessBinding);
        ASSERT_NE(nullptr, clearcoatNormalBinding);
        ASSERT_NE(nullptr, albedoBinding->textureView);
        ASSERT_NE(nullptr, normalBinding->textureView);
        ASSERT_NE(nullptr, metallicRoughnessBinding->textureView);
        ASSERT_NE(nullptr, clearcoatNormalBinding->textureView);

        EXPECT_EQ(gpuResources.GetTexture(albedo.GetId()), albedoBinding->textureView->GetTexture());
        EXPECT_EQ(RHIFormat::BC1_UNORM_SRGB, albedoBinding->textureView->GetFormat());
        EXPECT_EQ(gpuResources.GetTexture(normal.GetId()), normalBinding->textureView->GetTexture());
        EXPECT_EQ(RHIFormat::BC5_UNORM, normalBinding->textureView->GetFormat());
        EXPECT_EQ(gpuResources.GetTexture(metallicRoughness.GetId()),
                  metallicRoughnessBinding->textureView->GetTexture());
        EXPECT_EQ(RHIFormat::BC3_UNORM, metallicRoughnessBinding->textureView->GetFormat());
        EXPECT_EQ(gpuResources.GetTexture(clearcoatNormal.GetId()),
                  clearcoatNormalBinding->textureView->GetTexture());
        EXPECT_EQ(RHIFormat::RGBA8_UNORM, clearcoatNormalBinding->textureView->GetFormat());

        ASSERT_NE(result.constantBuffer, nullptr);
        const MaterialGPUConstants constants =
            ReadMaterialConstants(*static_cast<FakeBuffer*>(result.constantBuffer.Get()));
        EXPECT_EQ(expectedFlags, constants.textureFlags);
        EXPECT_EQ(static_cast<float>(MaterialNormalMapEncoding::XYUnorm),
                  constants.uvTransforms[static_cast<size_t>(MaterialUploadTextureSlot::Normal)]
                      .rotationUVSet.w);
        EXPECT_EQ(static_cast<float>(MaterialNormalMapEncoding::RGBUnorm),
                  constants.uvTransforms[static_cast<size_t>(MaterialUploadTextureSlot::ClearcoatNormal)]
                      .rotationUVSet.w);

        materialSystem.Shutdown();
        viewCache.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialSystemCreatesExplicitMipFilteredMaterialSampler)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);

        FakeDescriptorSetLayout materialSetLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(&device, &materialSetLayout, &gpuResources.GetRegistry()));

        ASSERT_FALSE(device.createdSamplerDescs.empty());
        const RHISamplerDesc& samplerDesc = device.createdSamplerDescs.back();
        EXPECT_EQ(RHIFilterMode::Linear, samplerDesc.minFilter);
        EXPECT_EQ(RHIFilterMode::Linear, samplerDesc.magFilter);
        EXPECT_EQ(RHIFilterMode::Linear, samplerDesc.mipFilter);
        EXPECT_EQ(RHIAddressMode::Repeat, samplerDesc.addressU);
        EXPECT_EQ(RHIAddressMode::Repeat, samplerDesc.addressV);
        EXPECT_EQ(RHIAddressMode::Repeat, samplerDesc.addressW);
        EXPECT_TRUE(samplerDesc.anisotropyEnable);
        EXPECT_FLOAT_EQ(8.0f, samplerDesc.maxAnisotropy);

        materialSystem.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialSetPreservesPerTextureSamplerSemantics)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);

        ResourceViewCache viewCache;
        viewCache.Initialize(&device);

        FakeDescriptorSetLayout materialSetLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(
            &device, &materialSetLayout, &gpuResources.GetRegistry()));

        const Resource::TextureHandle texture = CreateTextureResource(502);
        gpuResources.UploadImmediate(texture.Get());
        ASSERT_TRUE(gpuResources.IsGPUReady(texture.GetId()));

        auto material = std::make_shared<Material>("SamplerSemanticMaterial");
        TextureInfo baseColor("base-color.png");
        baseColor.wrapS = TextureInfo::WrapMode::ClampToEdge;
        baseColor.wrapT = TextureInfo::WrapMode::MirrorRepeat;
        baseColor.minFilter = TextureInfo::FilterMode::Nearest;
        baseColor.magFilter = TextureInfo::FilterMode::Nearest;
        material->SetBaseColorTexture(baseColor);

        TextureInfo normal("normal.png");
        normal.minFilter = TextureInfo::FilterMode::Linear;
        material->SetNormalTexture(normal);

        TextureInfo metallicRoughness("metallic-roughness.png");
        metallicRoughness.minFilter =
            TextureInfo::FilterMode::LinearMipmapNearest;
        material->SetMetallicRoughnessTexture(metallicRoughness);

        TextureInfo occlusion("occlusion.png");
        occlusion.minFilter = TextureInfo::FilterMode::NearestMipmapLinear;
        material->SetOcclusionTexture(occlusion);

        TextureInfo emissive("emissive.png");
        emissive.minFilter = TextureInfo::FilterMode::LinearMipmapLinear;
        material->SetEmissiveTexture(emissive);

        Resource::MaterialResource materialResource;
        materialResource.SetId(503);
        materialResource.SetName("SamplerSemanticMaterialResource");
        materialResource.SetMaterialData(material);
        materialResource.SetTexture("albedo", texture);
        materialResource.SetTexture("normal", texture);
        materialResource.SetTexture("metallic_roughness", texture);
        materialResource.SetTexture("ao", texture);
        materialResource.SetTexture("emissive", texture);

        const MaterialBindingResult result = materialSystem.PrepareMaterialBinding(
            gpuResources.ResolveOrUpload(&materialResource), &viewCache);
        ASSERT_EQ(MaterialBindingStatus::Ready, result.status);
        ASSERT_TRUE(result.IsDrawable());

        const auto samplerAt = [&result](uint32 binding) -> const FakeSampler*
        {
            const RHIDescriptorBinding* descriptor =
                FindBinding(result.descriptorSet, binding);
            return descriptor
                ? static_cast<const FakeSampler*>(descriptor->sampler)
                : nullptr;
        };

        const FakeSampler* baseColorSampler = samplerAt(
            GetMaterialSamplerDescriptorBinding(MaterialUploadTextureSlot::BaseColor));
        ASSERT_NE(nullptr, baseColorSampler);
        const RHISamplerDesc& baseColorDesc = baseColorSampler->GetDesc();
        EXPECT_EQ(RHIFilterMode::Nearest, baseColorDesc.minFilter);
        EXPECT_EQ(RHIFilterMode::Nearest, baseColorDesc.magFilter);
        EXPECT_EQ(RHIFilterMode::Nearest, baseColorDesc.mipFilter);
        EXPECT_FLOAT_EQ(0.0f, baseColorDesc.maxLod);
        EXPECT_EQ(RHIAddressMode::ClampToEdge, baseColorDesc.addressU);
        EXPECT_EQ(RHIAddressMode::MirrorRepeat, baseColorDesc.addressV);

        const FakeSampler* normalSampler = samplerAt(
            GetMaterialSamplerDescriptorBinding(MaterialUploadTextureSlot::Normal));
        ASSERT_NE(nullptr, normalSampler);
        const RHISamplerDesc& normalDesc = normalSampler->GetDesc();
        EXPECT_EQ(RHIFilterMode::Linear, normalDesc.minFilter);
        EXPECT_EQ(RHIFilterMode::Nearest, normalDesc.mipFilter);
        EXPECT_FLOAT_EQ(0.0f, normalDesc.maxLod);

        const FakeSampler* metallicRoughnessSampler = samplerAt(
            GetMaterialSamplerDescriptorBinding(
                MaterialUploadTextureSlot::MetallicRoughness));
        ASSERT_NE(nullptr, metallicRoughnessSampler);
        const RHISamplerDesc& metallicRoughnessDesc =
            metallicRoughnessSampler->GetDesc();
        EXPECT_EQ(RHIFilterMode::Linear, metallicRoughnessDesc.minFilter);
        EXPECT_EQ(RHIFilterMode::Nearest, metallicRoughnessDesc.mipFilter);
        EXPECT_GT(metallicRoughnessDesc.maxLod, 0.0f);

        const FakeSampler* occlusionSampler = samplerAt(
            GetMaterialSamplerDescriptorBinding(MaterialUploadTextureSlot::Occlusion));
        ASSERT_NE(nullptr, occlusionSampler);
        const RHISamplerDesc& occlusionDesc = occlusionSampler->GetDesc();
        EXPECT_EQ(RHIFilterMode::Nearest, occlusionDesc.minFilter);
        EXPECT_EQ(RHIFilterMode::Linear, occlusionDesc.mipFilter);

        const FakeSampler* emissiveSampler = samplerAt(
            GetMaterialSamplerDescriptorBinding(MaterialUploadTextureSlot::Emissive));
        ASSERT_NE(nullptr, emissiveSampler);
        const RHISamplerDesc& emissiveDesc = emissiveSampler->GetDesc();
        EXPECT_EQ(RHIFilterMode::Linear, emissiveDesc.minFilter);
        EXPECT_EQ(RHIFilterMode::Linear, emissiveDesc.mipFilter);

        materialSystem.Shutdown();
        viewCache.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialDescriptorSetsKeepEnvironmentIBLFrameOwned)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);

        ResourceViewCache viewCache;
        viewCache.Initialize(&device);

        FakeDescriptorSetLayout materialSetLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(
            &device, &materialSetLayout, &gpuResources.GetRegistry()));

        RHIDescriptorSet* defaultSet = materialSystem.GetDefaultMaterialSet();
        ASSERT_NE(nullptr, defaultSet);
        for (uint32 slot = 0; slot < RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT; ++slot)
        {
            const auto textureSlot = static_cast<MaterialUploadTextureSlot>(slot);
            const RHIDescriptorBinding* texture = FindBinding(
                defaultSet, GetMaterialTextureDescriptorBinding(textureSlot));
            ASSERT_NE(nullptr, texture);
            EXPECT_NE(nullptr, texture->textureView);

            const RHIDescriptorBinding* sampler = FindBinding(
                defaultSet,
                GetMaterialSamplerDescriptorBinding(textureSlot));
            ASSERT_NE(nullptr, sampler);
            EXPECT_NE(nullptr, sampler->sampler);
            EXPECT_EQ(nullptr, sampler->textureView);
        }
        const RHIDescriptorBinding* defaultParameterTable =
            FindBinding(defaultSet, RVX_MATERIAL_DESCRIPTOR_PARAMETER_TABLE_BINDING);
        ASSERT_NE(nullptr, defaultParameterTable);
        ASSERT_NE(nullptr, defaultParameterTable->buffer);
        EXPECT_TRUE(HasFlag(defaultParameterTable->buffer->GetUsage(),
                            RHIBufferUsage::Structured));
        EXPECT_TRUE(HasFlag(defaultParameterTable->buffer->GetUsage(),
                            RHIBufferUsage::ShaderResource));

        Resource::MaterialResource materialResource;
        materialResource.SetId(501);
        materialResource.SetName("FrameOwnedIBLMaterial");
        materialResource.SetMaterialData(std::make_shared<Material>());
        const MaterialBindingResult result =
            materialSystem.PrepareMaterialBinding(
                gpuResources.ResolveOrUpload(&materialResource),
                &viewCache);
        ASSERT_TRUE(result.IsDrawable());
        for (uint32 slot = 0; slot < RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT; ++slot)
        {
            const auto textureSlot = static_cast<MaterialUploadTextureSlot>(slot);
            const RHIDescriptorBinding* texture = FindBinding(
                result.descriptorSet,
                GetMaterialTextureDescriptorBinding(textureSlot));
            ASSERT_NE(nullptr, texture);
            EXPECT_NE(nullptr, texture->textureView);

            const RHIDescriptorBinding* sampler = FindBinding(
                result.descriptorSet,
                GetMaterialSamplerDescriptorBinding(textureSlot));
            ASSERT_NE(nullptr, sampler);
            EXPECT_NE(nullptr, sampler->sampler);
            EXPECT_EQ(nullptr, sampler->textureView);
        }
        const RHIDescriptorBinding* parameterTable =
            FindBinding(result.descriptorSet,
                        RVX_MATERIAL_DESCRIPTOR_PARAMETER_TABLE_BINDING);
        ASSERT_NE(nullptr, parameterTable);
        EXPECT_EQ(defaultParameterTable->buffer, parameterTable->buffer);

        materialSystem.Shutdown();
        viewCache.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation,
         MaterialParameterTableUsesStableResourceSlotsAndExactParameters)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);
        ResourceViewCache viewCache;
        viewCache.Initialize(&device);
        FakeDescriptorSetLayout materialSetLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(
            &device, &materialSetLayout, &gpuResources.GetRegistry()));

        auto firstMaterial = std::make_shared<Material>("FirstTableMaterial");
        firstMaterial->SetBaseColor(Vec4(0.2f, 0.3f, 0.4f, 1.0f));
        firstMaterial->SetMetallicFactor(0.25f);
        firstMaterial->SetRoughnessFactor(0.75f);
        Resource::MaterialResource firstResource;
        firstResource.SetId(801);
        firstResource.SetName("FirstTableMaterial");
        firstResource.SetMaterialData(firstMaterial);

        auto secondMaterial = std::make_shared<Material>("SecondTableMaterial");
        secondMaterial->SetBaseColor(Vec4(0.8f, 0.7f, 0.6f, 1.0f));
        secondMaterial->SetMetallicFactor(0.9f);
        secondMaterial->SetRoughnessFactor(0.1f);
        Resource::MaterialResource secondResource;
        secondResource.SetId(802);
        secondResource.SetName("SecondTableMaterial");
        secondResource.SetMaterialData(secondMaterial);

        const RenderResourceHandle first =
            gpuResources.ResolveOrUpload(&firstResource);
        const RenderResourceHandle second =
            gpuResources.ResolveOrUpload(&secondResource);
        ASSERT_TRUE(first.IsValid());
        ASSERT_TRUE(second.IsValid());
        const MaterialInstanceBindingKey firstKey =
            materialSystem.ResolveInstanceBindingKey(first);
        const MaterialInstanceBindingKey secondKey =
            materialSystem.ResolveInstanceBindingKey(second);
        EXPECT_TRUE(firstKey.parameterTableCompatible);
        EXPECT_EQ(firstKey, secondKey);

        const std::array requests = {
            MaterialParameterTableEntryRequest{first, true},
            MaterialParameterTableEntryRequest{second, true}};
        MaterialParameterTableSnapshot snapshot;
        ASSERT_TRUE(materialSystem.CreateMaterialParameterTableSnapshot(
            requests, &viewCache, snapshot));
        EXPECT_EQ(snapshot.materialCount, 2u);
        EXPECT_EQ(snapshot.slotCount, std::max(first.slot, second.slot) + 1u);
        ASSERT_EQ(snapshot.buffer->GetStride(), sizeof(MaterialGPUConstants));
        ASSERT_EQ(snapshot.slotCount,
                  snapshot.rasterMaterialSemanticKeysBySlot.size());
        ASSERT_LT(first.slot, snapshot.rasterMaterialSemanticKeysBySlot.size());
        ASSERT_LT(second.slot, snapshot.rasterMaterialSemanticKeysBySlot.size());
        EXPECT_NE(0u, snapshot.rasterMaterialSemanticKeysBySlot[first.slot]);
        EXPECT_NE(0u, snapshot.rasterMaterialSemanticKeysBySlot[second.slot]);
        EXPECT_TRUE(snapshot.containsResolvedRasterBindingEvidence);
        ASSERT_EQ(2u, snapshot.resolvedRasterBindingEvidence.size());
        EXPECT_EQ(first,
                  snapshot.resolvedRasterBindingEvidence[0].material);
        EXPECT_EQ(second,
                  snapshot.resolvedRasterBindingEvidence[1].material);
        for (const MaterialParameterTableBindingEvidence& evidence :
             snapshot.resolvedRasterBindingEvidence)
        {
            EXPECT_TRUE(evidence.IsValid());
            EXPECT_FALSE(evidence.fallbackUsed);
            EXPECT_EQ(GetMaterialParameterLayoutHashV2(),
                      evidence.parameterLayoutHash);
        }

        auto* buffer = static_cast<FakeBuffer*>(snapshot.buffer.Get());
        const std::vector<uint8>& bytes = buffer->GetStorage();
        MaterialGPUConstants firstConstants{};
        MaterialGPUConstants secondConstants{};
        std::memcpy(&firstConstants,
                    bytes.data() + first.slot * sizeof(MaterialGPUConstants),
                    sizeof(firstConstants));
        std::memcpy(&secondConstants,
                    bytes.data() + second.slot * sizeof(MaterialGPUConstants),
                    sizeof(secondConstants));
        EXPECT_FLOAT_EQ(firstConstants.metallicFactor, 0.25f);
        EXPECT_FLOAT_EQ(firstConstants.roughnessFactor, 0.75f);
        EXPECT_FLOAT_EQ(secondConstants.metallicFactor, 0.9f);
        EXPECT_FLOAT_EQ(secondConstants.roughnessFactor, 0.1f);

        MaterialBindingOptions firstTableOptions;
        firstTableOptions.materialParameterTable = snapshot.buffer.Get();
        const MaterialBindingResult firstTableBinding =
            materialSystem.PrepareMaterialBinding(
                first, &viewCache, firstTableOptions);
        ASSERT_TRUE(firstTableBinding.IsDrawable());
        EXPECT_EQ(snapshot.rasterMaterialSemanticKeysBySlot[first.slot],
                  firstTableBinding.descriptorContentKey);
        const RHIDescriptorBinding* firstTableDescriptor =
            FindBinding(firstTableBinding.descriptorSet,
                        RVX_MATERIAL_DESCRIPTOR_PARAMETER_TABLE_BINDING);
        ASSERT_NE(nullptr, firstTableDescriptor);
        EXPECT_EQ(snapshot.buffer.Get(), firstTableDescriptor->buffer);

        MaterialParameterTableSnapshot nextFrameSnapshot;
        ASSERT_TRUE(materialSystem.CreateMaterialParameterTableSnapshot(
            requests, &viewCache, nextFrameSnapshot));
        ASSERT_NE(snapshot.buffer.Get(), nextFrameSnapshot.buffer.Get());
        materialSystem.BeginFrame();
        MaterialBindingOptions nextFrameOptions;
        nextFrameOptions.materialParameterTable =
            nextFrameSnapshot.buffer.Get();
        const MaterialBindingResult nextFrameBinding =
            materialSystem.PrepareMaterialBinding(
                first, &viewCache, nextFrameOptions);
        ASSERT_TRUE(nextFrameBinding.IsDrawable());
        const RHIDescriptorBinding* nextFrameTableDescriptor =
            FindBinding(nextFrameBinding.descriptorSet,
                        RVX_MATERIAL_DESCRIPTOR_PARAMETER_TABLE_BINDING);
        ASSERT_NE(nullptr, nextFrameTableDescriptor);
        EXPECT_EQ(nextFrameSnapshot.buffer.Get(),
                  nextFrameTableDescriptor->buffer);
        EXPECT_NE(firstTableBinding.descriptorSet,
                  nextFrameBinding.descriptorSet);

        const std::array conflicting = {
            MaterialParameterTableEntryRequest{first, true},
            MaterialParameterTableEntryRequest{
                RenderResourceHandle{first.slot, first.generation + 1u}, true}};
        EXPECT_FALSE(materialSystem.CreateMaterialParameterTableSnapshot(
            conflicting, &viewCache, snapshot));

        materialSystem.Shutdown();
        viewCache.Shutdown();
        gpuResources.Shutdown();
    }


    TEST(MaterialSystemValidation,
         MaterialClassificationTableUsesStableSlotsWithoutTextureResolution)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        ASSERT_TRUE(gpuResources.Initialize(&device));
        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(
            &device, &materialLayout, &gpuResources.GetRegistry()));

        MaterialDefinition toon;
        toon.descriptor.shadingModel = MaterialShadingModel::ToonLit;
        toon.descriptor.programFamily = std::string(
            GetMaterialProgramFamily(MaterialShadingModel::ToonLit));
        toon.parameters.toonBands = 6.0f;
        toon.parameters.toonSpecularThreshold = 0.55f;
        toon.parameters.toonRimStrength = 1.5f;
        toon.parameters.toonOutlineWidth = 3.0f;
        toon.parameters.toonShadowTint = {0.25f, 0.5f, 0.75f};
        Resource::MaterialResource resource;
        resource.SetId(9901u);
        resource.SetName("ToonClassificationMaterial");
        ASSERT_TRUE(resource.SetMaterialDefinition(toon));
        const RenderResourceHandle material =
            gpuResources.ResolveOrUpload(&resource);
        ASSERT_TRUE(material.IsValid());

        const std::array handles = {material};
        MaterialParameterTableSnapshot first;
        ASSERT_TRUE(materialSystem.CreateMaterialClassificationTableSnapshot(
            handles, first));
        ASSERT_TRUE(first.IsValid());
        EXPECT_EQ(first.schemaVersion,
                  RVX_MATERIAL_PARAMETER_TABLE_SCHEMA_VERSION);
        EXPECT_EQ(first.stride, sizeof(MaterialGPUConstants));
        EXPECT_NE(first.contentHash, 0u);
        ASSERT_LT(material.slot, first.slotCount);
        ASSERT_LT(material.slot, first.rasterMaterialSemanticKeysBySlot.size());
        EXPECT_NE(first.rasterMaterialSemanticKeysBySlot[material.slot], 0u);
        ASSERT_EQ(first.valueOnlyRowEvidence.size(), first.slotCount);
        const MaterialParameterTableRowEvidence& toonEvidence =
            first.valueOnlyRowEvidence[material.slot];
        EXPECT_EQ(toonEvidence.stableSlot, material.slot);
        EXPECT_TRUE(toonEvidence.isAsset);
        EXPECT_EQ(toonEvidence.shadingModel, MaterialShadingModel::ToonLit);
        EXPECT_EQ(toonEvidence.programFamilyHash,
                  GetMaterialProgramFamilyValueIdentity("toon-lit-v2"));
        EXPECT_EQ(toonEvidence.parameterLayoutHash,
                  GetMaterialParameterLayoutHashV2());
        EXPECT_FLOAT_EQ(toonEvidence.toonBands, 6.0f);
        EXPECT_FLOAT_EQ(toonEvidence.toonSpecularThreshold, 0.55f);
        EXPECT_FLOAT_EQ(toonEvidence.toonRimStrength, 1.5f);
        EXPECT_FLOAT_EQ(toonEvidence.toonOutlineWidth, 3.0f);
        EXPECT_EQ(toonEvidence.toonShadowTint,
                  (Vec3{0.25f, 0.5f, 0.75f}));
        EXPECT_TRUE(toonEvidence.toonParametersValid);
        EXPECT_TRUE(toonEvidence.IsStructurallyValid());

        const auto* firstBuffer = static_cast<const FakeBuffer*>(first.buffer.Get());
        const std::vector<uint8>& bytes = firstBuffer->GetStorage();
        ASSERT_GE(bytes.size(),
                  (static_cast<size_t>(material.slot) + 1U) *
                      sizeof(MaterialGPUConstants));
        MaterialGPUConstants constants{};
        std::memcpy(&constants,
                    bytes.data() +
                        static_cast<size_t>(material.slot) *
                            sizeof(MaterialGPUConstants),
                    sizeof(constants));
        EXPECT_EQ(constants.shadingModel, static_cast<uint32>(
            MaterialGPUShadingModel::ToonLit));
        EXPECT_EQ(constants.materialTableIndex, material.slot);
        EXPECT_FLOAT_EQ(constants.toonBands, 6.0f);
        EXPECT_FLOAT_EQ(constants.toonSpecularThreshold, 0.55f);
        EXPECT_FLOAT_EQ(constants.toonRimStrength, 1.5f);
        EXPECT_FLOAT_EQ(constants.toonOutlineWidth, 3.0f);
        EXPECT_EQ(constants.toonShadowTint,
                  (Vec4{0.25f, 0.5f, 0.75f, 0.0f}));

        MaterialParameterTableSnapshot second;
        ASSERT_TRUE(materialSystem.CreateMaterialClassificationTableSnapshot(
            handles, second));
        EXPECT_EQ(first.contentHash, second.contentHash);
        EXPECT_EQ(first.rasterMaterialSemanticKeysBySlot,
                  second.rasterMaterialSemanticKeysBySlot);
        EXPECT_EQ(first.valueOnlyRowEvidence.size(),
                  second.valueOnlyRowEvidence.size());
        EXPECT_EQ(first.valueOnlyRowEvidence[material.slot].programFamilyHash,
                  second.valueOnlyRowEvidence[material.slot].programFamilyHash);

        EXPECT_NE(first.buffer.Get(), second.buffer.Get());
        const auto hash = first.contentHash;
        const auto key = first.rasterMaterialSemanticKeysBySlot[material.slot];
        second.rasterMaterialSemanticKeysBySlot[material.slot] = 0;
        const std::array duplicates = {material, material};
        device.bufferCommitSucceeds = false;
        EXPECT_FALSE(materialSystem.CreateMaterialClassificationTableSnapshot(duplicates, second));
        EXPECT_FALSE(second.buffer);
        device.bufferCommitSucceeds = true;
        ASSERT_TRUE(materialSystem.CreateMaterialClassificationTableSnapshot(duplicates, second));
        EXPECT_EQ(second.materialCount, 1u);
        EXPECT_EQ(second.contentHash, hash);
        EXPECT_EQ(second.rasterMaterialSemanticKeysBySlot[material.slot], key);
        const std::array conflicting = {
            material,
            RenderResourceHandle{material.slot, material.generation + 1u}};
        MaterialParameterTableSnapshot rejected;
        EXPECT_FALSE(materialSystem.CreateMaterialClassificationTableSnapshot(
            conflicting, rejected));
        EXPECT_FALSE(rejected.IsValid());

        const auto revision = gpuResources.GetRegistry().GetContentRevision();
        ASSERT_TRUE(gpuResources.RequestRelease(material));
        EXPECT_EQ(revision, gpuResources.GetRegistry().GetContentRevision());
        EXPECT_FALSE(materialSystem.CreateMaterialClassificationTableSnapshot(handles, rejected));
        EXPECT_FALSE(rejected.IsValid());
        ASSERT_TRUE(gpuResources.GetRegistry().Release(material));
        EXPECT_FALSE(materialSystem.CreateMaterialClassificationTableSnapshot(handles, rejected));
        EXPECT_FALSE(rejected.IsValid());
        EXPECT_TRUE(first.IsValid());
        materialSystem.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation,
         EmptyMaterialClassificationTablePublishesDefaultSentinel)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        ASSERT_TRUE(gpuResources.Initialize(&device));
        FakeDescriptorSetLayout materialLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(
            &device, &materialLayout, &gpuResources.GetRegistry()));

        MaterialParameterTableSnapshot first;
        ASSERT_TRUE(materialSystem.CreateMaterialClassificationTableSnapshot(
            {}, first));
        ASSERT_TRUE(first.IsValid());
        EXPECT_TRUE(first.usesDefaultClassificationSentinel);
        EXPECT_EQ(first.slotCount, 1u);
        EXPECT_EQ(first.materialCount, 1u);
        EXPECT_EQ(first.schemaVersion,
                  RVX_MATERIAL_PARAMETER_TABLE_SCHEMA_VERSION);
        EXPECT_EQ(first.stride, sizeof(MaterialGPUConstants));
        EXPECT_NE(first.contentHash, 0u);
        ASSERT_EQ(first.rasterMaterialSemanticKeysBySlot.size(), 1u);
        EXPECT_NE(first.rasterMaterialSemanticKeysBySlot[0], 0u);
        ASSERT_EQ(first.valueOnlyRowEvidence.size(), 1u);
        const MaterialParameterTableRowEvidence& sentinelEvidence =
            first.valueOnlyRowEvidence.front();
        EXPECT_EQ(sentinelEvidence.stableSlot, 0u);
        EXPECT_FALSE(sentinelEvidence.isAsset);
        EXPECT_EQ(sentinelEvidence.shadingModel,
                  MaterialShadingModel::StandardLit);
        EXPECT_EQ(sentinelEvidence.programFamilyHash,
                  GetMaterialProgramFamilyValueIdentity("standard-lit-v2"));
        EXPECT_EQ(sentinelEvidence.parameterLayoutHash,
                  GetMaterialParameterLayoutHashV2());
        EXPECT_FALSE(sentinelEvidence.toonParametersValid);
        EXPECT_TRUE(sentinelEvidence.IsStructurallyValid());

        const auto* firstBuffer =
            static_cast<const FakeBuffer*>(first.buffer.Get());
        ASSERT_NE(firstBuffer, nullptr);
        ASSERT_EQ(firstBuffer->GetStorage().size(),
                  sizeof(MaterialGPUConstants));
        MaterialGPUConstants constants{};
        std::memcpy(&constants,
                    firstBuffer->GetStorage().data(),
                    sizeof(constants));
        EXPECT_EQ(constants.shadingModel,
                  static_cast<uint32>(MaterialGPUShadingModel::StandardLit));
        EXPECT_EQ(constants.materialTableIndex, 0u);

        MaterialParameterTableSnapshot second;
        ASSERT_TRUE(materialSystem.CreateMaterialClassificationTableSnapshot(
            {}, second));
        EXPECT_TRUE(second.usesDefaultClassificationSentinel);
        EXPECT_EQ(first.contentHash, second.contentHash);
        EXPECT_EQ(first.rasterMaterialSemanticKeysBySlot,
                  second.rasterMaterialSemanticKeysBySlot);

        materialSystem.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialSetFallsBackWhenTextureIsNotGPUReady)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);

        ResourceViewCache viewCache;
        viewCache.Initialize(&device);

        FakeDescriptorSetLayout materialSetLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(&device, &materialSetLayout, &gpuResources.GetRegistry()));

        Resource::TextureHandle albedo = CreateTextureResource(302);
        ASSERT_NE(RenderResourcePublicState::GPUReady, gpuResources.GetResourceState(albedo.GetId()));

        Resource::MaterialResource materialResource;
        ConfigureMaterialWithAlbedo(materialResource, albedo);
        RHIDescriptorSet* descriptorSet = materialSystem.PrepareMaterialBinding(gpuResources.ResolveOrUpload(&materialResource), &viewCache).descriptorSet;

        ASSERT_NE(nullptr, descriptorSet);

        const RHIDescriptorBinding* defaultAlbedoBinding = FindBinding(materialSystem.GetDefaultMaterialSet(), 1);
        const RHIDescriptorBinding* albedoBinding = FindBinding(descriptorSet, 1);
        ASSERT_NE(nullptr, defaultAlbedoBinding);
        ASSERT_NE(nullptr, albedoBinding);
        ASSERT_NE(nullptr, defaultAlbedoBinding->textureView);
        ASSERT_NE(nullptr, albedoBinding->textureView);

        EXPECT_EQ(defaultAlbedoBinding->textureView, albedoBinding->textureView);
        EXPECT_EQ(nullptr, gpuResources.GetTexture(albedo.GetId()));

        materialSystem.Shutdown();
        viewCache.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialSetFallsBackWhenTextureUploadFailed)
    {
        FakeDevice device;
        RenderRuntimeTestHarness gpuResources;
        gpuResources.Initialize(&device);

        ResourceViewCache viewCache;
        viewCache.Initialize(&device);

        FakeDescriptorSetLayout materialSetLayout;
        MaterialSystem materialSystem;
        ASSERT_TRUE(materialSystem.Initialize(&device, &materialSetLayout, &gpuResources.GetRegistry()));

        Resource::TextureHandle albedo = CreateTextureResource(
            303,
            Resource::TextureFormat::RGBA8,
            {255, 255, 255});
        gpuResources.UploadImmediate(albedo.Get());
        ASSERT_EQ(RenderResourcePublicState::Reserved,
                  gpuResources.GetResourceState(albedo.GetId()));

        Resource::MaterialResource materialResource;
        ConfigureMaterialWithAlbedo(materialResource, albedo);
        RHIDescriptorSet* descriptorSet = materialSystem.PrepareMaterialBinding(gpuResources.ResolveOrUpload(&materialResource), &viewCache).descriptorSet;

        ASSERT_NE(nullptr, descriptorSet);

        const RHIDescriptorBinding* defaultAlbedoBinding = FindBinding(materialSystem.GetDefaultMaterialSet(), 1);
        const RHIDescriptorBinding* albedoBinding = FindBinding(descriptorSet, 1);
        ASSERT_NE(nullptr, defaultAlbedoBinding);
        ASSERT_NE(nullptr, albedoBinding);
        ASSERT_NE(nullptr, defaultAlbedoBinding->textureView);
        ASSERT_NE(nullptr, albedoBinding->textureView);

        EXPECT_EQ(defaultAlbedoBinding->textureView, albedoBinding->textureView);
        EXPECT_EQ(nullptr, gpuResources.GetTexture(albedo.GetId()));

        materialSystem.Shutdown();
        viewCache.Shutdown();
        gpuResources.Shutdown();
    }

    TEST(MaterialSystemValidation, MaterialResourceTracksShaderRuntimeContractAndDependency)
    {
        Resource::MaterialResource materialResource;
        materialResource.SetId(601);
        materialResource.SetName("ShaderContractMaterial");
        materialResource.SetMaterialData(std::make_shared<Material>());

        Resource::ShaderHandle shader = CreateShaderResource(602);
        ASSERT_TRUE(shader->HasValidRuntimeContract());

        materialResource.SetShader(shader);

        EXPECT_TRUE(materialResource.HasShader());
        EXPECT_TRUE(materialResource.HasValidShaderRuntimeContract());
        EXPECT_EQ(materialResource.GetShaderRuntimeContractHash(), shader->GetRuntimeContractHash());
        EXPECT_EQ(materialResource.GetShader().Get(), shader.Get());

        const Resource::MaterialShaderContractSnapshot snapshot =
            materialResource.GetShaderContractSnapshot();
        EXPECT_TRUE(snapshot.shaderAssigned);
        EXPECT_TRUE(snapshot.shaderLoaded);
        EXPECT_TRUE(snapshot.shaderContractValid);
        EXPECT_EQ(snapshot.shaderResourceId, shader.GetId());
        EXPECT_EQ(snapshot.shaderContractHash, shader->GetRuntimeContractHash());
        EXPECT_EQ(snapshot.shaderPayloadHash, shader->GetRuntimeContract().payloadHash);
        EXPECT_EQ(snapshot.shaderContractKey, shader->GetRuntimeContract().cacheKey);
        EXPECT_NE(snapshot.shaderContractKey.find("backend=DX12"), std::string::npos);
        EXPECT_NE(snapshot.shaderContractKey.find("stage=Pixel"), std::string::npos);

        const std::string snapshotJson = materialResource.ExportShaderContractSnapshotJson();
        EXPECT_NE(snapshotJson.find("\"schemaVersion\": 1"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"schemaId\": \"RVX.Resource.MaterialShaderContractSnapshot\""),
                  std::string::npos);
        EXPECT_NE(snapshotJson.find("\"id\": \"materialShaderContractSnapshotJson\""), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"kind\": \"MaterialShaderContractSnapshotJson\""), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"contentType\": \"application/json\""), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"contentHash\": \"\""), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"relativePath\": \"\""), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"material\": {"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"resourceId\": 601"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"name\": \"ShaderContractMaterial\""), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"shader\": {"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"assigned\": true"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"loaded\": true"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"contractValid\": true"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"resourceId\": 602"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"contractHash\": " +
                                    std::to_string(shader->GetRuntimeContractHash())),
                  std::string::npos);
        EXPECT_NE(snapshotJson.find("\"payloadHash\": " +
                                    std::to_string(shader->GetRuntimeContract().payloadHash)),
                  std::string::npos);
        EXPECT_NE(snapshotJson.find("\"contractKey\": "), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"diagnosticMessage\": \"Shader runtime contract is valid.\""),
                  std::string::npos);
        EXPECT_FALSE(materialResource.SaveShaderContractSnapshotJson(nullptr));
        EXPECT_FALSE(materialResource.SaveShaderContractSnapshotJson(""));

        const auto suffix = std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count());
        const std::filesystem::path snapshotPath =
            std::filesystem::temp_directory_path() /
            ("RVX_MaterialShaderContractSnapshot_" + suffix + ".json");
        const std::string snapshotPathString = snapshotPath.string();
        ASSERT_TRUE(materialResource.SaveShaderContractSnapshotJson(snapshotPathString.c_str()));
        EXPECT_EQ(ReadTextFile(snapshotPath), snapshotJson);
        std::error_code removeError;
        std::filesystem::remove(snapshotPath, removeError);

        const std::vector<Resource::ResourceId> deps = materialResource.GetRequiredDependencies();
        EXPECT_NE(std::find(deps.begin(), deps.end(), shader.GetId()), deps.end());
    }

    TEST(MaterialSystemValidation, MaterialResourceReportsInvalidShaderRuntimeContract)
    {
        Resource::MaterialResource materialResource;
        materialResource.SetId(603);
        materialResource.SetName("InvalidShaderContractMaterial");

        Resource::ShaderHandle shader = CreateShaderResource(604, false);
        ASSERT_FALSE(shader->HasValidRuntimeContract());

        materialResource.SetShader(shader);

        EXPECT_TRUE(materialResource.HasShader());
        EXPECT_FALSE(materialResource.HasValidShaderRuntimeContract());
        EXPECT_EQ(materialResource.GetShaderRuntimeContractHash(), 0u);

        const Resource::MaterialShaderContractSnapshot snapshot =
            materialResource.GetShaderContractSnapshot();
        EXPECT_TRUE(snapshot.shaderAssigned);
        EXPECT_TRUE(snapshot.shaderLoaded);
        EXPECT_FALSE(snapshot.shaderContractValid);
        EXPECT_EQ(snapshot.shaderResourceId, shader.GetId());
        EXPECT_EQ(snapshot.shaderPayloadHash, shader->GetRuntimeContract().payloadHash);
        EXPECT_EQ(snapshot.shaderContractHash, 0u);
        EXPECT_NE(snapshot.diagnosticMessage.find("source path"), std::string::npos);

        const std::string snapshotJson = materialResource.ExportShaderContractSnapshotJson();
        EXPECT_NE(snapshotJson.find("\"schemaId\": \"RVX.Resource.MaterialShaderContractSnapshot\""),
                  std::string::npos);
        EXPECT_NE(snapshotJson.find("\"kind\": \"MaterialShaderContractSnapshotJson\""),
                  std::string::npos);
        EXPECT_NE(snapshotJson.find("\"name\": \"InvalidShaderContractMaterial\""), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"assigned\": true"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"loaded\": true"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"contractValid\": false"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"resourceId\": 604"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"contractHash\": 0"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"payloadHash\": " +
                                    std::to_string(shader->GetRuntimeContract().payloadHash)),
                  std::string::npos);
        EXPECT_NE(snapshotJson.find("\"contractKey\": \"\""), std::string::npos);
        EXPECT_NE(snapshotJson.find("source path"), std::string::npos);
    }

    TEST(MaterialSystemValidation, MaterialResourceShaderContractSnapshotJsonReportsMissingShader)
    {
        Resource::MaterialResource materialResource;
        materialResource.SetId(605);
        materialResource.SetName("MissingShaderMaterial");
        materialResource.SetMaterialData(std::make_shared<Material>());

        EXPECT_FALSE(materialResource.HasShader());
        EXPECT_FALSE(materialResource.HasValidShaderRuntimeContract());
        EXPECT_EQ(materialResource.GetShaderRuntimeContractHash(), 0u);

        const Resource::MaterialShaderContractSnapshot snapshot =
            materialResource.GetShaderContractSnapshot();
        EXPECT_FALSE(snapshot.shaderAssigned);
        EXPECT_FALSE(snapshot.shaderLoaded);
        EXPECT_FALSE(snapshot.shaderContractValid);
        EXPECT_EQ(snapshot.shaderResourceId, Resource::InvalidResourceId);
        EXPECT_EQ(snapshot.shaderContractHash, 0u);
        EXPECT_EQ(snapshot.shaderPayloadHash, 0u);
        EXPECT_TRUE(snapshot.shaderContractKey.empty());
        EXPECT_EQ(snapshot.diagnosticMessage, "Material has no shader assigned.");

        const std::string snapshotJson = materialResource.ExportShaderContractSnapshotJson();
        EXPECT_NE(snapshotJson.find("\"schemaId\": \"RVX.Resource.MaterialShaderContractSnapshot\""),
                  std::string::npos);
        EXPECT_NE(snapshotJson.find("\"id\": \"materialShaderContractSnapshotJson\""),
                  std::string::npos);
        EXPECT_NE(snapshotJson.find("\"kind\": \"MaterialShaderContractSnapshotJson\""),
                  std::string::npos);
        EXPECT_NE(snapshotJson.find("\"resourceId\": 605"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"name\": \"MissingShaderMaterial\""), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"assigned\": false"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"loaded\": false"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"contractValid\": false"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"resourceId\": " +
                                    std::to_string(Resource::InvalidResourceId)),
                  std::string::npos);
        EXPECT_NE(snapshotJson.find("\"contractHash\": 0"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"payloadHash\": 0"), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"contractKey\": \"\""), std::string::npos);
        EXPECT_NE(snapshotJson.find("\"diagnosticMessage\": \"Material has no shader assigned.\""),
                  std::string::npos);
    }
} // namespace
