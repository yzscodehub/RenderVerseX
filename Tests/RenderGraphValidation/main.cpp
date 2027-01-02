#include "Core/Core.h"
#include "Graph/RenderSetupRecorder.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Graph/RenderGraphCompiler.h"
#include "Render/Graph/RenderGraphExecutor.h"
#include "Render/Graph/TransientResourcePool.h"
#include "../Common/RenderGraphValidationAccess.h"
#include "Resources/RenderRetirementQueue.h"
#include "Resources/RenderSubmissionTracker.h"
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace RVX;

namespace RVX
{
    struct RenderGraphExecutionTestAccess
    {
        static bool MarkAdopted(RenderGraphExecution& execution)
        {
            return execution.MarkAdopted();
        }

        static bool Commit(RenderGraphExecution& execution,
                           const GPUCompletionToken& completion)
        {
            return execution.Commit(completion);
        }
    };
} // namespace RVX

namespace
{
    std::string ReadTextFile(const std::filesystem::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }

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
            , m_format(desc.format == RHIFormat::Unknown
                           ? texture->GetFormat()
                           : desc.format)
            , m_range(desc.subresourceRange)
        {
        }

        RHIFormat GetFormat() const override { return m_format; }
        const RHISubresourceRange& GetSubresourceRange() const override
        {
            return m_range;
        }

    private:
        RHIFormat m_format = RHIFormat::Unknown;
        RHISubresourceRange m_range;
    };

    class FakeBuffer final : public RHIBuffer
    {
    public:
        explicit FakeBuffer(const RHIBufferDesc& desc)
            : m_desc(desc)
        {
        }

        uint64 GetSize() const override { return m_desc.size; }
        RHIBufferUsage GetUsage() const override { return m_desc.usage; }
        RHIMemoryType GetMemoryType() const override { return m_desc.memoryType; }
        uint32 GetStride() const override { return m_desc.stride; }
        void* Map() override
        {
            if (m_desc.memoryType != RHIMemoryType::Upload || m_desc.size > 65536)
                return nullptr;
            storage.resize(static_cast<size_t>(m_desc.size), 0xDD);
            return storage.data();
        }
        void Unmap() override {}
        bool CommitMappedWrite() override { return !failCommit; }
        std::vector<uint8> storage;
        bool failCommit = false;

    private:
        RHIBufferDesc m_desc;
    };

    class FakeHeap final : public RHIHeap
    {
    public:
        explicit FakeHeap(const RHIHeapDesc& desc)
            : m_desc(desc)
        {
        }

        uint64 GetSize() const override { return m_desc.size; }
        RHIHeapType GetType() const override { return m_desc.type; }
        RHIHeapFlags GetFlags() const override { return m_desc.flags; }

    private:
        RHIHeapDesc m_desc;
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
        void Begin() override {}
        void End() override {}
        void Reset() override {}
        void BeginEvent(const char* name, uint32 = 0) override
        {
            if (name)
            {
                events.push_back(name);
            }
        }
        void EndEvent() override {}
        void SetMarker(const char*, uint32 = 0) override {}
        void BufferBarrier(const RHIBufferBarrier& barrier) override { bufferBarriers.push_back(barrier); }
        void TextureBarrier(const RHITextureBarrier& barrier) override { textureBarriers.push_back(barrier); }
        void Barriers(std::span<const RHIBufferBarrier> buffers, std::span<const RHITextureBarrier> textures) override
        {
            bufferBarriers.insert(bufferBarriers.end(), buffers.begin(), buffers.end());
            textureBarriers.insert(textureBarriers.end(), textures.begin(), textures.end());
        }
        void AliasingBarriers(
            std::span<const RHIResourceAliasingBarrier> barriers) override
        {
            aliasingBarriers.insert(aliasingBarriers.end(),
                                    barriers.begin(),
                                    barriers.end());
        }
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
        void CopyBufferToTexture(RHIBuffer*, RHITexture*, const RHIBufferTextureCopyDesc&) override {}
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
        void SignalFence(RHIFence*, uint64 value) override { signaledFenceValues.push_back(value); }
        void WaitFence(RHIFence*, uint64 value) override { waitedFenceValues.push_back(value); }

        std::vector<std::string> events;
        std::vector<RHIBufferBarrier> bufferBarriers;
        std::vector<RHITextureBarrier> textureBarriers;
        std::vector<RHIResourceAliasingBarrier> aliasingBarriers;
        std::vector<uint64> signaledFenceValues;
        std::vector<uint64> waitedFenceValues;

    private:
        RHICommandQueueType m_queueType = RHICommandQueueType::Graphics;
    };

    class FakeFence final : public RHIFence
    {
    public:
        explicit FakeFence(uint64 initialValue = 0)
            : m_completedValue(initialValue)
        {
        }

        uint64 GetCompletedValue() const override { return m_completedValue; }
        void Signal(uint64 value) override { m_completedValue = value; }
        void SignalOnQueue(uint64 value, RHICommandQueueType) override { m_completedValue = value; }
        void Wait(uint64 value, uint64 = UINT64_MAX) override { m_completedValue = value; }

    private:
        uint64 m_completedValue = 0;
    };

    class FakeDevice final : public IRHIDevice
    {
    public:
        FakeDevice()
        {
            m_capabilities.supportsExplicitResourceBarriers = true;
            m_capabilities.supportsBufferRangeBarriers = true;
            m_capabilities.queueTopology.logicalQueueDomains[
                static_cast<uint8>(RHICommandQueueType::Compute)] =
                GPUQueueDomain::Compute;
        }

        RHIBufferRef CreateBuffer(const RHIBufferDesc& desc) override
        {
            ++createBufferCount;
            return RHIBufferRef(new FakeBuffer(desc));
        }

        RHITextureRef CreateTexture(const RHITextureDesc& desc) override
        {
            ++textureCreateAttemptCount;
            if (createTextureCount >= failTextureCreationAfter)
            {
                return {};
            }
            ++createTextureCount;
            return RHITextureRef(new FakeTexture(desc));
        }

        RHITextureViewRef CreateTextureView(
            RHITexture* texture,
            const RHITextureViewDesc& desc = {}) override
        {
            ++textureViewCreateAttemptCount;
            if (!texture || createTextureViewCount >= failTextureViewCreationAfter)
                return {};
            ++createTextureViewCount;
            return RHITextureViewRef(new FakeTextureView(texture, desc));
        }
        RHISamplerRef CreateSampler(const RHISamplerDesc&) override { return {}; }
        RHIShaderRef CreateShader(const RHIShaderDesc&) override { return {}; }
        RHIHeapRef CreateHeap(const RHIHeapDesc& desc) override
        {
            return m_capabilities.supportsExplicitAliasingBarriers
                ? RHIHeapRef(new FakeHeap(desc))
                : RHIHeapRef{};
        }
        RHITextureRef CreatePlacedTexture(
            RHIHeap*, uint64, const RHITextureDesc& desc) override
        {
            if (!m_capabilities.supportsExplicitAliasingBarriers)
            {
                return {};
            }
            ++createPlacedTextureCount;
            return RHITextureRef(new FakeTexture(desc));
        }
        RHIBufferRef CreatePlacedBuffer(
            RHIHeap*, uint64, const RHIBufferDesc& desc) override
        {
            if (!m_capabilities.supportsExplicitAliasingBarriers)
            {
                return {};
            }
            ++createPlacedBufferCount;
            return RHIBufferRef(new FakeBuffer(desc));
        }
        MemoryRequirements GetTextureMemoryRequirements(const RHITextureDesc&) override
        {
            ++textureMemoryRequirementQueryCount;
            return m_capabilities.supportsExplicitAliasingBarriers
                ? MemoryRequirements{65536, 65536}
                : MemoryRequirements{};
        }
        MemoryRequirements GetBufferMemoryRequirements(const RHIBufferDesc&) override
        {
            ++bufferMemoryRequirementQueryCount;
            return m_capabilities.supportsExplicitAliasingBarriers
                ? MemoryRequirements{65536, 256}
                : MemoryRequirements{};
        }
        RHIDescriptorSetLayoutRef CreateDescriptorSetLayout(const RHIDescriptorSetLayoutDesc&) override { return {}; }
        RHIPipelineLayoutRef CreatePipelineLayout(const RHIPipelineLayoutDesc&) override { return {}; }
        RHIPipelineRef CreateGraphicsPipeline(const RHIGraphicsPipelineDesc&) override { return {}; }
        RHIPipelineRef CreateComputePipeline(const RHIComputePipelineDesc&) override { return {}; }
        RHIDescriptorSetRef CreateDescriptorSet(const RHIDescriptorSetDesc&) override { return {}; }
        RHIQueryPoolRef CreateQueryPool(const RHIQueryPoolDesc&) override { return {}; }
        RHICommandContextRef CreateCommandContext(RHICommandQueueType type) override
        {
            return RHICommandContextRef(new FakeCommandContext(type));
        }
        uint64 SubmitCommandContext(
            RHICommandContext*, RHIFence* signalFence) override
        {
            if (!m_timelineSubmissionEnabled || !signalFence)
                return 0;
            const uint64 value = ++m_lastTimelineSubmissionValue;
            if (deferTimelineSignals)
                deferredFence = RHIFenceRef(signalFence);
            else
                signalFence->Signal(value);
            return value;
        }
        uint64 SubmitCommandContexts(std::span<RHICommandContext* const>, RHIFence*) override { return 0; }
        uint64 SubmitQueuePlan(const RHIQueueSubmissionPlan& plan,
                               RHIFence* signalFence) override
        {
            lastSubmittedQueuePlan = plan;
            queuePlanFence = RHIFenceRef(signalFence);
            return ++lastQueuePlanFenceValue;
        }
        RHISwapChainRef CreateSwapChain(const RHISwapChainDesc&) override { return {}; }
        RHIFenceRef CreateFence(uint64 initialValue = 0) override { return RHIFenceRef(new FakeFence(initialValue)); }
        void WaitForFence(RHIFence*, uint64) override {}
        void WaitIdle() override
        {
            ++waitIdleCount;
            if (textureObservedAtIdle)
                textureReferencesAtIdle = textureObservedAtIdle->GetRefCount();
        }
        void BeginFrame() override {}
        void EndFrame() override {}
        uint32 GetCurrentFrameIndex() const override { return 0; }
        RHIStagingBufferRef CreateStagingBuffer(const RHIStagingBufferDesc&) override { return {}; }
        RHIRingBufferRef CreateRingBuffer(const RHIRingBufferDesc&) override { return {}; }
        RHIMemoryStats GetMemoryStats() const override { return {}; }
        void BeginResourceGroup(const char*) override {}
        void EndResourceGroup() override {}
        const RHICapabilities& GetCapabilities() const override
        {
            ++capabilityQueryCount;
            return m_capabilities;
        }
        RHIBackendType GetBackendType() const override { return RHIBackendType::DX12; }

        RHICapabilities& MutableCapabilities() { return m_capabilities; }

        void EnableTimelineRetirement()
        {
            m_timelineSubmissionEnabled = true;
            m_capabilities.backendType = RHIBackendType::DX12;
            m_capabilities.adapterName = "RenderGraphLifetimeFake";
            m_capabilities.driverVersion = "1";
            m_capabilities.supportsComputePipeline = true;
            m_capabilities.supportsDescriptorSets = true;
            m_capabilities.supportsDynamicDescriptorOffsets = true;
            m_capabilities.maxDescriptorSets = 4;
            m_capabilities.supportsExplicitResourceBarriers = true;
            m_capabilities.supportsBufferRangeBarriers = false;
            m_capabilities.supportsDefaultQueueFenceSignal = true;
            m_capabilities.supportsExplicitQueueFenceSignal = true;
            m_capabilities.supportsAsyncCompute = true;
            m_capabilities.dx12.resourceBindingTier = 2;
            m_capabilities.queueTopology.completionMode =
                RHIQueueCompletionMode::NativeTimeline;
            m_capabilities.queueTopology.logicalQueueDomains = {
                GPUQueueDomain::Graphics,
                GPUQueueDomain::Compute,
                GPUQueueDomain::Copy};
            m_capabilities.queueTopology.activeDomainCount = 3;
        }

        uint32 createTextureCount = 0;
        uint32 waitIdleCount = 0;
        RHITexture* textureObservedAtIdle = nullptr;
        uint32 textureReferencesAtIdle = 0;
        uint32 createBufferCount = 0;
        uint32 createPlacedTextureCount = 0;
        uint32 createPlacedBufferCount = 0;
        uint32 createTextureViewCount = 0;
        uint32 textureViewCreateAttemptCount = 0;
        uint32 textureCreateAttemptCount = 0;
        uint32 failTextureCreationAfter =
            std::numeric_limits<uint32>::max();
        uint32 failTextureViewCreationAfter =
            std::numeric_limits<uint32>::max();
        uint32 textureMemoryRequirementQueryCount = 0;
        uint32 bufferMemoryRequirementQueryCount = 0;
        mutable uint32 capabilityQueryCount = 0;
        RHIQueueSubmissionPlan lastSubmittedQueuePlan;
        RHIFenceRef queuePlanFence;
        uint64 lastQueuePlanFenceValue = 0;
        bool deferTimelineSignals = false;
        RHIFenceRef deferredFence;

    private:
        RHICapabilities m_capabilities;
        bool m_timelineSubmissionEnabled = false;
        uint64 m_lastTimelineSubmissionValue = 0;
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

    class ScopedJobSystem final
    {
    public:
        explicit ScopedJobSystem(size_t workerCount)
            : m_restoreInitialized(JobSystem::Get().IsInitialized()),
              m_restoreWorkerCount(m_restoreInitialized
                                       ? JobSystem::Get().GetWorkerCount()
                                       : 0U)
        {
            JobSystem::Get().Shutdown();
            JobSystem::Get().Initialize(workerCount);
        }

        ~ScopedJobSystem()
        {
            JobSystem::Get().Shutdown();
            if (m_restoreInitialized)
                JobSystem::Get().Initialize(m_restoreWorkerCount);
        }

    private:
        bool m_restoreInitialized = false;
        size_t m_restoreWorkerCount = 0;
    };
} // namespace

// =============================================================================
// RenderGraph Validation Tests
// =============================================================================

TEST(RenderGraphValidation, GraphCreation)
{
    RenderGraph graph;
    // Just test construction/destruction
}

TEST(RenderGraphValidation, FrozenGraphvizEscapesNamesAndChecksEachResourceKind)
{
    RenderGraph::Diagnostics snapshot;
    auto& texture = snapshot.resources.emplace_back();
    texture.type = RenderGraph::DiagnosticResourceType::Texture;
    texture.index = 0;
    texture.name = "Tex\"A\\B\nC";
    auto& buffer = snapshot.resources.emplace_back();
    buffer.type = RenderGraph::DiagnosticResourceType::Buffer;
    buffer.index = 0;
    buffer.name = "Buf";
    auto& pass = snapshot.passes.emplace_back();
    pass.index = 0;
    pass.name = "Pass\"D\\E\nF";
    auto& valid = pass.usages.emplace_back();
    valid.type = RenderGraph::DiagnosticResourceType::Texture;
    valid.resourceIndex = 0;
    valid.access = RenderGraph::DiagnosticAccessType::ReadWrite;
    pass.usages.push_back(valid);
    // Both kinds have only index 0, though the snapshot has two resources.
    auto& invalid = pass.usages.emplace_back();
    invalid.type = RenderGraph::DiagnosticResourceType::Texture;
    invalid.resourceIndex = 1;

    const auto dot = snapshot.ExportGraphviz();
    EXPECT_NE(dot.find("Tex\\\"A\\\\B\\nC"), std::string::npos);
    EXPECT_NE(dot.find("Pass\\\"D\\\\E\\nF"), std::string::npos);
    EXPECT_EQ(dot.find("tex1 ->"), std::string::npos);
    EXPECT_NE(dot.find("pass0 -> tex0"), std::string::npos);
    const auto read = dot.find("tex0 -> pass0");
    ASSERT_NE(read, std::string::npos);
    EXPECT_EQ(dot.find("tex0 -> pass0", read + 1), std::string::npos);
}

TEST(RenderGraphValidation, SetupTimingSeparatesPassCallsFromInclusiveFeatureCosts)
{
    struct Values {};
    RenderGraph graph;
    RenderSetupTiming profile;
    profile.sourceFrameSequence = 42;
    const auto add = [&]
    {
        graph.AddPass<Values>("SetupProbe", RenderGraphPassType::Graphics,
            [](RenderGraphBuilder&, Values&)
            {
                const ScopedRHICreationTimer timer(RHICreationKind::Buffer, 1024);
            },
            [](const Values&, RenderGraphPassContext&) {});
    };
    add();
    EXPECT_EQ(GetActiveRHICreationCounters(), nullptr);
    {
        RenderSetupRecorder recorder(profile);
        const ScopedRenderSetupMeasurement feature("Opaque", RenderSetupScope::Feature);
        for (int i = 0; i < 2; ++i)
        {
            add();
        }
        const ScopedRHICreationTimer texture(RHICreationKind::Texture);
    }
    add();
    EXPECT_EQ(GetActiveRHICreationCounters(), nullptr);
    ASSERT_TRUE(profile.complete);
    ASSERT_EQ(profile.measurements.size(), 3u);
    EXPECT_EQ(profile.sourceFrameSequence, 42u);
    const auto buffer = static_cast<size_t>(RHICreationKind::Buffer);
    const auto texture = static_cast<size_t>(RHICreationKind::Texture);
    for (size_t i = 0; i < 2; ++i)
    {
        const auto& event = profile.measurements[i];
        EXPECT_EQ(event.name, "SetupProbe");
        EXPECT_EQ(event.scope, RenderSetupScope::Pass);
        EXPECT_EQ(event.creations.byKind[buffer].calls, 1u);
        EXPECT_EQ(event.creations.byKind[buffer].requestedBytes, 1024u);
        EXPECT_EQ(event.creations.byKind[texture].calls, 0u);
    }
    const auto& outer = profile.measurements.back();
    EXPECT_EQ(outer.scope, RenderSetupScope::Feature);
    EXPECT_EQ(outer.creations.byKind[buffer].calls, 2u);
    EXPECT_EQ(outer.creations.byKind[texture].calls, 1u);
    EXPECT_GE(outer.nanoseconds, profile.measurements[0].nanoseconds + profile.measurements[1].nanoseconds);
}

TEST(RenderGraphValidation, TextureResourceCreation)
{
    RenderGraph graph;

    RHITextureDesc texDesc = RHITextureDesc::RenderTarget(1920, 1080, RHIFormat::RGBA16_FLOAT);
    texDesc.debugName = "TestRenderTarget";
    auto texture = graph.CreateTexture(texDesc);

    // Handle should be valid
    EXPECT_TRUE(texture.IsValid());
}

TEST(RenderGraphValidation,
     TransientPoolReservesFrameCapacityAndEvictsInactiveCohorts)
{
    FakeDevice device;
    TransientResourcePool pool;
    pool.Initialize(&device, nullptr, nullptr, 2U);
    pool.BeginFrame();

    const RHITextureDesc desc = RHITextureDesc::RenderTarget(
        64U, 64U, RHIFormat::RGBA16_FLOAT);
    TransientTextureLease first = pool.AcquireTextureLease(desc);
    ASSERT_TRUE(first);
    EXPECT_FALSE(first.reused);
    EXPECT_EQ(device.createTextureCount, 2U);
    RHITextureViewDesc viewDesc;
    viewDesc.format = RHIFormat::RGBA16_FLOAT;
    viewDesc.dimension = RHITextureDimension::Texture2D;
    viewDesc.subresourceRange = RHISubresourceRange::All();
    viewDesc.type = RHITextureViewType::RenderTarget;
    ASSERT_TRUE(first.GetOrCreateView(viewDesc));
    EXPECT_EQ(device.createTextureViewCount, 2U);

    TransientTextureLease second = pool.AcquireTextureLease(desc);
    ASSERT_TRUE(second);
    EXPECT_TRUE(second.reused);
    EXPECT_NE(first.texture, second.texture);
    EXPECT_EQ(device.createTextureCount, 2U);
    ASSERT_TRUE(second.GetOrCreateView(viewDesc));
    EXPECT_EQ(device.createTextureViewCount, 2U);

    // A third same-frame use grows by another complete two-frame cohort,
    // rather than leaving a single late-allocation slot.
    TransientTextureLease third = pool.AcquireTextureLease(desc);
    ASSERT_TRUE(third);
    EXPECT_FALSE(third.reused);
    EXPECT_EQ(device.createTextureCount, 4U);

    EXPECT_TRUE(first.AbortUnsubmitted());
    EXPECT_TRUE(second.AbortUnsubmitted());
    EXPECT_TRUE(third.AbortUnsubmitted());
    pool.EndFrame();
    EXPECT_EQ(pool.GetStats().texturePoolSize, 4U);

    // Once the whole descriptor cohort becomes inactive, ordinary eviction
    // still releases the reserve; resize/recipe changes cannot retain it.
    for (uint32 frame = 0; frame < 3U; ++frame)
    {
        pool.BeginFrame();
        pool.EndFrame();
    }
    pool.EvictUnused(3U);
    pool.EndFrame();
    EXPECT_EQ(pool.GetStats().texturePoolSize, 0U);
    pool.Shutdown();
}

TEST(RenderGraphValidation, ExplicitTextureViewIsDeclaredThenRealizedOnce)
{
    FakeDevice device;
    TransientResourcePool pool;
    pool.Initialize(&device);
    pool.BeginFrame();

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RenderGraphValidationAccess::SetTransientResourcePool(graph, &pool);
    RHITextureDesc depthDesc = RHITextureDesc::DepthStencil(
        128, 128, RHIFormat::D32_FLOAT);
    depthDesc.arraySize = 4;
    const RGTextureHandle depth = graph.CreateTexture(depthDesc);

    struct PassData
    {
        RGTextureViewHandle cascadeView;
        RGTextureHandle depth;
    };
    bool executed = false;
    graph.AddPass<PassData>(
        "ExplicitCascadeView",
        RenderGraphPassType::Graphics,
        [depth](RenderGraphBuilder& builder, PassData& data)
        {
            RHITextureViewDesc desc;
            desc.format = RHIFormat::D32_FLOAT;
            desc.dimension = RHITextureDimension::Texture2D;
            desc.subresourceRange = {
                0, 1, 2, 1, RHITextureAspect::Depth};
            desc.type = RHITextureViewType::DepthStencil;
            desc.debugName = "ExplicitCascadeLayer2";
            data.cascadeView = builder.CreateTextureView(depth, desc);
            data.cascadeView = builder.Write(
                data.cascadeView,
                MakeRGAccessDesc(
                    RHIResourceState::DepthWrite,
                    RHIShaderStage::None,
                    RHIDiscardIntent::Discard));
            data.depth = depth;
        },
        [&executed](const PassData& data, RenderGraphPassContext& context)
        {
            RHITextureView* view =
                context.GetTextureView(data.cascadeView);
            ASSERT_NE(view, nullptr);
            EXPECT_EQ(view->GetTexture(), context.GetTexture(data.depth));
            EXPECT_EQ(view->GetSubresourceRange().baseArrayLayer, 2u);
            EXPECT_EQ(view->GetSubresourceRange().arrayLayerCount, 1u);
            executed = true;
        });
    graph.SetExportState(depth, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    EXPECT_EQ(device.createTextureCount, 0u);
    EXPECT_EQ(device.createTextureViewCount, 0u);

    FakeCommandContext commandContext;
    RenderGraphValidationAccess::Execute(graph, commandContext);
    EXPECT_TRUE(executed);
    EXPECT_EQ(device.createTextureCount, 1u);
    EXPECT_EQ(device.createTextureViewCount, 1u);
    EXPECT_EQ(pool.GetStats().recordingTextureLeases, 1u);

    RenderGraphExecution execution = RenderGraphValidationAccess::TakeExecution(graph);
    ASSERT_TRUE(execution);
    EXPECT_TRUE(execution.AbortUnsubmitted());
    EXPECT_EQ(pool.GetStats().recordingTextureLeases, 0u);
    RenderGraphValidationAccess::Reset(graph);
    pool.EndFrame();
    pool.Shutdown();
}

TEST(RenderGraphValidation, TextureViewRealizationFailureRollsBackTextureLease)
{
    FakeDevice device;
    device.failTextureViewCreationAfter = 0u;
    TransientResourcePool pool;
    pool.Initialize(&device);
    pool.BeginFrame();

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RenderGraphValidationAccess::SetTransientResourcePool(graph, &pool);
    // The import remains in the definition even if allocating an unrelated
    // pass view fails. Both the binding and its owner must survive rollback.
    RHIBufferDesc bufferDesc;
    bufferDesc.size = 256;
    bufferDesc.usage = RHIBufferUsage::ShaderResource;
    auto imported = device.CreateBuffer(bufferDesc);
    ASSERT_TRUE(imported);
    EXPECT_FALSE(graph.RetainImportedResourceOwner({}));
    ASSERT_TRUE(graph.RetainImportedResourceOwner(Ref<RefCounted>(imported)));
    ASSERT_TRUE(graph.ImportBuffer(imported, RHIResourceState::ShaderResource).IsValid());
    EXPECT_EQ(imported->GetRefCount(), 3u);
    const RGTextureHandle color = graph.CreateTexture(
        RHITextureDesc::RenderTarget(
            64, 64, RHIFormat::RGBA8_UNORM));
    struct PassData
    {
        RGTextureViewHandle target;
    };
    graph.AddPass<PassData>(
        "FailViewRealization",
        RenderGraphPassType::Graphics,
        [color](RenderGraphBuilder& builder, PassData& data)
        {
            RHITextureViewDesc desc;
            desc.format = RHIFormat::RGBA8_UNORM;
            desc.dimension = RHITextureDimension::Texture2D;
            desc.subresourceRange = RHISubresourceRange::All();
            desc.type = RHITextureViewType::RenderTarget;
            data.target = builder.CreateTextureView(color, desc);
            data.target = builder.Write(
                data.target,
                MakeRGAccessDesc(RHIResourceState::RenderTarget));
        },
        [](const PassData&, RenderGraphPassContext&) {});
    graph.SetExportState(color, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    FakeCommandContext commandContext;
    RenderGraphValidationAccess::Execute(graph, commandContext);
    EXPECT_EQ(device.textureViewCreateAttemptCount, 1u);
    EXPECT_EQ(device.createTextureViewCount, 0u);
    EXPECT_EQ(pool.GetStats().recordingTextureLeases, 0u);
    EXPECT_EQ(pool.GetStats().leaseAbortCount, 1u);
    EXPECT_EQ(graph.GetCompileStats().partialRealizationRollbackCount, 1u);
    EXPECT_FALSE(RenderGraphValidationAccess::TakeExecution(graph));
    EXPECT_EQ(imported->GetRefCount(), 3u);

    RenderGraphValidationAccess::Reset(graph);
    EXPECT_EQ(imported->GetRefCount(), 1u);
    pool.EndFrame();
    pool.Shutdown();
}

TEST(RenderGraphValidation, TransientTextureViewsFollowPhysicalPoolSlotReuse)
{
    FakeDevice device;
    TransientResourcePool pool;
    pool.Initialize(&device);

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RenderGraphValidationAccess::SetTransientResourcePool(graph, &pool);

    const auto recordFrame = [&]()
    {
        RenderGraphValidationAccess::Reset(graph);
        const RGTextureHandle color = graph.CreateTexture(
            RHITextureDesc::RenderTarget(
                64, 64, RHIFormat::RGBA8_UNORM));
        struct PassData
        {
            RGTextureViewHandle target;
        };
        graph.AddPass<PassData>(
            "PooledExplicitView",
            RenderGraphPassType::Graphics,
            [color](RenderGraphBuilder& builder, PassData& data)
            {
                RHITextureViewDesc desc;
                desc.format = RHIFormat::RGBA8_UNORM;
                desc.dimension = RHITextureDimension::Texture2D;
                desc.subresourceRange = RHISubresourceRange::All();
                desc.type = RHITextureViewType::RenderTarget;
                data.target = builder.Write(
                    builder.CreateTextureView(color, desc),
                    MakeRGAccessDesc(RHIResourceState::RenderTarget));
            },
            [](const PassData& data, RenderGraphPassContext& context)
            {
                ASSERT_NE(context.GetTextureView(data.target), nullptr);
            });
        graph.SetExportState(color, RHIResourceState::ShaderResource);
        RenderGraphValidationAccess::Compile(graph);
        ASSERT_TRUE(graph.GetCompileStats().compileValid);
        FakeCommandContext commandContext;
        RenderGraphValidationAccess::Execute(graph, commandContext);
        RenderGraphExecution execution = RenderGraphValidationAccess::TakeExecution(graph);
        ASSERT_TRUE(execution);
        ASSERT_TRUE(execution.AbortUnsubmitted());
    };

    pool.BeginFrame();
    recordFrame();
    pool.EndFrame();
    EXPECT_EQ(device.createTextureCount, 1u);
    EXPECT_EQ(device.createTextureViewCount, 1u);
    EXPECT_EQ(pool.GetStats().textureViewMisses, 1u);
    EXPECT_EQ(pool.GetStats().textureViewHits, 0u);
    EXPECT_EQ(pool.GetStats().textureViewCount, 1u);

    pool.BeginFrame();
    recordFrame();
    pool.EndFrame();
    EXPECT_EQ(device.createTextureCount, 1u);
    EXPECT_EQ(device.createTextureViewCount, 1u);
    EXPECT_EQ(pool.GetStats().textureViewMisses, 0u);
    EXPECT_EQ(pool.GetStats().textureViewHits, 1u);
    EXPECT_EQ(pool.GetStats().textureViewCount, 1u);

    RenderGraphValidationAccess::Reset(graph);
    pool.Shutdown();
}

TEST(RenderGraphValidation, CompileIsIdempotentAndAllocationFree)
{
    FakeDevice device;
    device.MutableCapabilities().supportsQueueSubmissionPlan = true;

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(graph,
        RenderGraph::QueueExecutionMode::MultiQueue));

    const RGTextureHandle texture = graph.CreateTexture(
        RHITextureDesc::RenderTarget(
            64, 64, RHIFormat::RGBA8_UNORM));
    struct PassData
    {
        RGTextureHandle colorTarget;
    };
    graph.AddPass<PassData>(
        "AllocationFreeCompile",
        RenderGraphPassType::Graphics,
        [texture](RenderGraphBuilder& builder, PassData& data)
        {
            data.colorTarget = builder.Write(
                texture,
                MakeRGAccessDesc(
                    RHIResourceState::RenderTarget,
                    RHIShaderStage::None,
                    RHIDiscardIntent::Discard));
        },
        [](const PassData&, RHICommandContext&) {});
    graph.SetExportState(texture, RHIResourceState::ShaderResource);
    const uint32 capabilityQueriesBeforeCompile =
        device.capabilityQueryCount;

    RenderGraphCompileOptions compileOptions;
    compileOptions.queuePolicy = RGQueuePolicy::PreferMultiQueue;
    compileOptions.capabilities = device.MutableCapabilities();
    compileOptions.hasCapabilitySnapshot = true;

    RenderGraphValidationAccess::Compile(graph, compileOptions);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    const RenderGraph::SubmissionPlan firstPlan = graph.GetSubmissionPlan();
    const uint64 firstPlanHash = graph.GetCompileStats().planHash;
    EXPECT_NE(firstPlanHash, 0u);
    EXPECT_EQ(device.createTextureCount, 0u);
    EXPECT_EQ(device.createPlacedTextureCount, 0u);
    EXPECT_EQ(device.textureMemoryRequirementQueryCount, 0u);
    EXPECT_EQ(device.bufferMemoryRequirementQueryCount, 0u);
    EXPECT_EQ(device.capabilityQueryCount,
              capabilityQueriesBeforeCompile);
    EXPECT_EQ(graph.GetQueueExecutionMode(),
              RenderGraph::QueueExecutionMode::GraphicsOnly);
    ASSERT_EQ(firstPlan.queueBatches.size(), 1u);
    EXPECT_EQ(firstPlan.computeBatchCount, 0u);
    EXPECT_EQ(firstPlan.copyBatchCount, 0u);

    RenderGraphValidationAccess::Compile(graph, compileOptions);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    const RenderGraph::SubmissionPlan secondPlan = graph.GetSubmissionPlan();
    EXPECT_EQ(graph.GetCompileStats().planHash, firstPlanHash);
    EXPECT_EQ(device.createTextureCount, 0u);
    EXPECT_EQ(device.createPlacedTextureCount, 0u);
    EXPECT_EQ(device.textureMemoryRequirementQueryCount, 0u);
    EXPECT_EQ(device.bufferMemoryRequirementQueryCount, 0u);
    EXPECT_EQ(device.capabilityQueryCount,
              capabilityQueriesBeforeCompile);
    EXPECT_EQ(firstPlan.queueBatchCount, secondPlan.queueBatchCount);
    EXPECT_EQ(firstPlan.queueSyncCount, secondPlan.queueSyncCount);

    FakeCommandContext context;
    RenderGraphValidationAccess::Execute(graph, context);
    EXPECT_EQ(device.createTextureCount, 1u);
}

TEST(RenderGraphValidation, ExecutionObserverFollowsOnlyItsPhysicalSubmission)
{
    struct Observer final : IRenderGraphExecutionTerminalObserver
    {
        uint32 submitted = 0;
        uint32 retired = 0;
        uint32 aborted = 0;
        uint32 lost = 0;
        GPUCompletionToken token{};
        void OnRenderGraphSubmitted(const GPUCompletionToken& value) noexcept override
        {
            token = value;
            ++submitted;
        }
        void OnRenderGraphAborted() noexcept override { ++aborted; }
        void OnRenderGraphDeviceLost() noexcept override { ++lost; }
        void OnRenderGraphRetired() noexcept override { ++retired; }
    };
    FakeDevice device;
    FakeCommandContext context;
    RenderGraph graph;
    const auto prepare = [&](const std::shared_ptr<Observer>& observer)
    {
        struct Data { RGBufferHandle target; };
        RHIBufferDesc desc;
        desc.size = 256;
        desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
        desc.stride = 16;
        const auto buffer = graph.CreateBuffer(desc);
        EXPECT_TRUE(graph.ObserveExecution(observer));
        graph.AddPass<Data>("Observed", RenderGraphPassType::Compute,
            [buffer](RenderGraphBuilder& builder, Data& data) { data.target = builder.Write(buffer); },
            [](const Data&, RenderGraphPassContext&) {});
        graph.SetExportState(buffer, RHIResourceState::UnorderedAccess);
        RenderGraphCompileOptions options;
        options.capabilities = device.MutableCapabilities();
        options.hasCapabilitySnapshot = true;
        auto plan = RenderGraphCompiler{}.Compile(graph, options);
        EXPECT_TRUE(plan);
        EXPECT_FALSE(graph.DidPassSucceed(0, "Observed"));
        auto execution = RenderGraphExecutor{}.Prepare(plan, {&device, nullptr, &context});
        EXPECT_TRUE(graph.DidPassSucceed(0, "Observed"));
        EXPECT_FALSE(graph.DidPassSucceed(0, "Other"));
        EXPECT_FALSE(graph.DidPassSucceed(1, "Observed"));
        RenderGraphValidationAccess::Reset(graph);
        return execution;
    };
    EXPECT_FALSE(graph.ObserveExecution(nullptr));
    auto dropped = std::make_shared<Observer>();
    ASSERT_TRUE(graph.ObserveExecution(dropped));
    RenderGraphValidationAccess::Reset(graph);
    auto first = std::make_shared<Observer>();
    auto a = prepare(first);
    auto second = std::make_shared<Observer>();
    auto b = prepare(second);
    ASSERT_TRUE(a);
    ASSERT_TRUE(b);
    ASSERT_TRUE(a.AbortUnsubmitted());
    EXPECT_EQ(first->aborted, 1U);
    EXPECT_EQ(second->aborted, 0U);
    GPUCompletionToken token;
    ASSERT_TRUE(InsertGPUCompletionPoint(token, {GPUQueueDomain::Graphics, 57}));
    ASSERT_TRUE(RenderGraphExecutionTestAccess::MarkAdopted(b));
    ASSERT_TRUE(RenderGraphExecutionTestAccess::Commit(b, token));
    EXPECT_EQ(second->submitted, 1U);
    EXPECT_EQ(second->token.points[0], token.points[0]);
    EXPECT_EQ(first->submitted + dropped->submitted, 0U);
    EXPECT_EQ(dropped->aborted, 0U);
    ASSERT_TRUE(b.Retire());
    EXPECT_EQ(second->retired, 1U);
    auto third = std::make_shared<Observer>();
    auto c = prepare(third);
    ASSERT_TRUE(c.MarkDeviceLost());
    EXPECT_EQ(third->lost, 1U);
    EXPECT_EQ(third->submitted, 0U);
}

TEST(RenderGraphValidation, PublicPlanIsOneShotAndFreezesDefinition)
{
    FakeDevice device;
    TransientResourcePool pool;
    pool.Initialize(&device);

    RenderGraph graph;
    const RGTextureHandle texture = graph.CreateTexture(
        RHITextureDesc::RenderTarget(32, 32, RHIFormat::RGBA8_UNORM));
    struct PassData
    {
        RGTextureHandle target;
    };
    graph.AddPass<PassData>(
        "OneShotPublicPlan",
        RenderGraphPassType::Graphics,
        [texture](RenderGraphBuilder& builder, PassData& data)
        {
            data.target = builder.Write(texture, RHIResourceState::RenderTarget);
        },
        [](const PassData&, RHICommandContext&) {});
    graph.SetExportState(texture, RHIResourceState::ShaderResource);

    RenderGraphCompileOptions options;
    options.capabilities = device.MutableCapabilities();
    options.hasCapabilitySnapshot = true;
    RenderGraphCompiler compiler;
    CompiledRenderGraphPlan plan = compiler.Compile(graph, options);
    ASSERT_TRUE(plan);
    EXPECT_EQ(device.createTextureCount, 0u);

    EXPECT_FALSE(graph.CreateTexture(
        RHITextureDesc::RenderTarget(8, 8, RHIFormat::RGBA8_UNORM)).IsValid());
    EXPECT_FALSE(graph.CreateBuffer(RHIBufferDesc{}).IsValid());

    FakeCommandContext context;
    RenderGraphExecutionEnvironment environment;
    environment.device = &device;
    environment.transientResourcePool = &pool;
    environment.graphicsContext = &context;
    RenderGraphExecutor executor;
    RenderGraphExecution execution = executor.Prepare(plan, environment);
    ASSERT_TRUE(execution);
    EXPECT_FALSE(plan);
    EXPECT_EQ(device.createTextureCount, 1u);
    EXPECT_EQ(graph.GetCompileStats().physicalRealizationCount, 1u);

    RenderGraphExecution replay = executor.Prepare(plan, environment);
    EXPECT_FALSE(replay);
    ASSERT_TRUE(execution.AbortUnsubmitted());
    pool.Shutdown();
}

TEST(RenderGraphValidation, ConstantRangesHonorAlignmentAndRecordingLifetime)
{
    for (uint64 alignment : {0u, 64u, 256u, 512u})
    {
        SCOPED_TRACE(alignment);
        FakeDevice device;
        device.MutableCapabilities().constantBufferRangeAlignment = alignment;
        constexpr uint64 NarrowRange = 16u * 1024u;
        const bool narrowDevice = alignment == 64u;
        device.MutableCapabilities().maxConstantBufferRange = narrowDevice ? NarrowRange : 65536u;
        FakeCommandContext commands;
        RHIBufferDesc desc;
        desc.size = 1024;
        desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
        FakeBuffer output(desc);
        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &device);
        const auto imported = RenderGraphValidationAccess::ImportBuffer(graph, &output, RHIResourceState::Common);
        struct Data { RGBufferHandle output; };
        RGConstantRange first;
        RGConstantRange second;
        constexpr uint32 a = 0xF01D7832, b = 0x1212ABCD;
        graph.AddPass<Data>("PackConstants", RenderGraphPassType::Graphics,
            [&](RenderGraphBuilder& builder, Data& data)
            {
                data.output = builder.Write(imported, RHIResourceState::UnorderedAccess);
            },
            [&](const Data&, RenderGraphPassContext& context)
            {
                EXPECT_FALSE(context.UploadConstants(device, nullptr, sizeof(a), "Null"));
                EXPECT_FALSE(context.UploadConstants(device, &a, 0, "Empty"));
                EXPECT_FALSE(context.UploadConstants(device, &a, 65537, "TooLarge"));
                first = context.UploadConstants(device, &a, sizeof(a), "First");
                second = context.UploadConstants(device, &b, sizeof(b), "Second");
                ASSERT_TRUE(first);
                ASSERT_TRUE(second);
                EXPECT_EQ(first.size, std::max<uint64>(alignment, 256u));
                EXPECT_EQ(first.offset, 0u);
                EXPECT_EQ(second.offset, alignment == 0 ? 0 : first.size);
                EXPECT_EQ(first.buffer == second.buffer, alignment != 0);
                EXPECT_EQ(device.createBufferCount, alignment == 0 ? 2u : 1u);
                if (alignment)
                {
                    static_cast<FakeBuffer*>(first.buffer)->failCommit = true;
                    EXPECT_FALSE(context.UploadConstants(device, &a, sizeof(a), "Failed"));
                    const auto replacement = context.UploadConstants(device, &a, sizeof(a), "Replacement");
                    ASSERT_TRUE(replacement);
                    EXPECT_NE(first.buffer, replacement.buffer);
                    EXPECT_EQ(replacement.offset, 0u);
                    std::array<uint8, 65536> large{};
                    if (narrowDevice)
                    {
                        EXPECT_FALSE(context.UploadConstants(device, large.data(), NarrowRange + 1u, "AboveLimit"));
                        const auto exact = context.UploadConstants(device, large.data(), NarrowRange, "AtLimit");
                        ASSERT_TRUE(exact);
                        EXPECT_EQ(exact.buffer, replacement.buffer);
                        EXPECT_EQ(exact.offset, replacement.size);
                        EXPECT_EQ(exact.size, NarrowRange);
                        return;
                    }
                    const auto overflow = context.UploadConstants(device, large.data(), large.size(), "NextPage");
                    ASSERT_TRUE(overflow);
                    EXPECT_NE(replacement.buffer, overflow.buffer);
                    EXPECT_EQ(overflow.size, large.size());
                }
            });
        ASSERT_EQ(graph.GetRecordedPassCount(), 1u);
        EXPECT_EQ(graph.GetRecordedPassName(0), "PackConstants");
        EXPECT_TRUE(graph.GetRecordedPassName(1).empty());
        EXPECT_EQ(graph.GetRecordedPassName(0), graph.GetDiagnostics().passes.at(0).name);
        graph.SetExportState(imported, RHIResourceState::ShaderResource);
        RenderGraphValidationAccess::Compile(graph);
        ASSERT_TRUE(graph.GetCompileStats().compileValid);
        RenderGraphValidationAccess::Execute(graph, commands);
        RenderGraphExecution execution = RenderGraphValidationAccess::TakeExecution(graph);
        ASSERT_TRUE(execution);
        ASSERT_TRUE(first);
        ASSERT_TRUE(second);
        RenderGraphValidationAccess::Reset(graph);
        // The execution now owns the pages even after a graph reset.
        const auto verify = [](const RGConstantRange& range, uint32 expected)
        {
            const auto& data = static_cast<const FakeBuffer*>(range.buffer)->storage;
            ASSERT_GE(data.size(), range.offset + range.size);
            EXPECT_EQ(std::memcmp(data.data() + range.offset, &expected, sizeof(expected)), 0);
            EXPECT_TRUE(std::all_of(data.begin() + range.offset + sizeof(expected),
                                    data.begin() + range.offset + range.size, [](uint8 value) { return value == 0; }));
        };
        verify(first, a);
        verify(second, b);
        EXPECT_TRUE(execution.AbortUnsubmitted());
    }
}

TEST(RenderGraphValidation, ExecuteDiagnosticsRecordsGraphicsQueueTimeline)
{
    RenderGraph graph;

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
    FakeBuffer buffer(bufferDesc);

    RGBufferHandle imported = RenderGraphValidationAccess::ImportBuffer(graph, &buffer, RHIResourceState::Common);

    struct BufferPassData
    {
        RGBufferHandle buffer;
    };

    graph.AddPass<BufferPassData>(
        "GraphicsTimeline",
        RenderGraphPassType::Graphics,
        [imported](RenderGraphBuilder& builder, BufferPassData& data)
        {
            data.buffer = builder.Write(imported, RHIResourceState::UnorderedAccess);
        },
        [](const BufferPassData&, RHICommandContext&) {});

    graph.SetExportState(imported, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    FakeCommandContext ctx;
    RenderGraphValidationAccess::Execute(graph, ctx);

    const auto& stats = graph.GetCompileStats();
    EXPECT_EQ(stats.lastExecutedPassCount, 1u);

    RenderGraph::Diagnostics diagnostics = graph.GetDiagnostics();
    ASSERT_EQ(diagnostics.passes.size(), 1u);
    EXPECT_TRUE(diagnostics.passes[0].executedLastRun);
    EXPECT_TRUE(diagnostics.passes[0].semanticExecutionSucceededLastRun);
    EXPECT_TRUE(diagnostics.passes[0].semanticExecutionDiagnostic.empty());
    const auto outcomes = graph.GetPassOutcomes();
    ASSERT_EQ(outcomes.size(), 1u);
    EXPECT_TRUE(outcomes[0].executedLastRun);
    EXPECT_TRUE(outcomes[0].semanticExecutionSucceededLastRun);
    EXPECT_TRUE(outcomes[0].semanticExecutionDiagnostic.empty());
    EXPECT_EQ(diagnostics.passes[0].executionQueue, RenderGraph::DiagnosticExecutionQueue::Graphics);
    EXPECT_EQ(diagnostics.passes[0].executionSerial, 0u);

    std::string dump = graph.ExportDiagnosticsText();
    EXPECT_NE(dump.find("Last execution: passes=1"), std::string::npos);
    EXPECT_NE(dump.find("GraphicsTimeline type=Graphics culled=false executed=true semanticSuccess=true queue=Graphics serial=0"), std::string::npos);
}

TEST(RenderGraphValidation,
     ExecuteDiagnosticsDistinguishesCallbackEntryFromSemanticFailure)
{
    RenderGraph graph;

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::Structured |
                       RHIBufferUsage::UnorderedAccess;
    FakeBuffer buffer(bufferDesc);
    const RGBufferHandle imported = RenderGraphValidationAccess::ImportBuffer(
        graph, &buffer, RHIResourceState::Common);

    struct BufferPassData
    {
        RGBufferHandle buffer;
    };
    graph.AddPass<BufferPassData>(
        "SemanticFailure",
        RenderGraphPassType::Graphics,
        [imported](RenderGraphBuilder& builder, BufferPassData& data)
        {
            data.buffer = builder.Write(
                imported, RHIResourceState::UnorderedAccess);
        },
        [](const BufferPassData&, RenderGraphPassContext& context)
        {
            context.MarkExecutionFailed("required draw was not recorded");
        });
    graph.SetExportState(imported, RHIResourceState::ShaderResource);

    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    FakeCommandContext commands;
    RenderGraphValidationAccess::Execute(graph, commands);

    const RenderGraph::Diagnostics diagnostics = graph.GetDiagnostics();
    ASSERT_EQ(diagnostics.passes.size(), 1u);
    EXPECT_TRUE(diagnostics.passes[0].executedLastRun);
    EXPECT_FALSE(diagnostics.passes[0].semanticExecutionSucceededLastRun);
    EXPECT_EQ(diagnostics.passes[0].semanticExecutionDiagnostic,
              "required draw was not recorded");
    const auto outcomes = graph.GetPassOutcomes();
    ASSERT_EQ(outcomes.size(), diagnostics.passes.size());
    EXPECT_EQ(outcomes.front().name, diagnostics.passes.front().name);
    EXPECT_EQ(outcomes.front().culled, diagnostics.passes.front().culled);
    EXPECT_TRUE(outcomes.front().executedLastRun);
    EXPECT_FALSE(outcomes.front().semanticExecutionSucceededLastRun);
    EXPECT_EQ(outcomes.front().semanticExecutionDiagnostic, "required draw was not recorded");

    const std::string json = graph.ExportDiagnosticsJson();
    EXPECT_NE(json.find("\"semanticExecutionSucceededLastRun\": false"),
              std::string::npos);
    EXPECT_NE(json.find(
                  "\"semanticExecutionDiagnostic\": \"required draw was not recorded\""),
              std::string::npos);
}

TEST(RenderGraphValidation, UnsubmittedExecutionAbortReusesTextureWithoutPublishingFinalAccess)
{
    FakeDevice device;
    TransientResourcePool pool;
    pool.Initialize(&device);

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RenderGraphValidationAccess::SetTransientResourcePool(graph, &pool);

    RHITextureDesc texDesc =
        RHITextureDesc::RenderTarget(128, 64, RHIFormat::RGBA8_UNORM);
    texDesc.debugName = "RenderGraphValidation.PooledTexture";

    auto buildFrame = [&]() {
        struct PassData
        {
            RGTextureHandle output;
        };

        RGTextureHandle texture = graph.CreateTexture(texDesc);
        graph.AddPass<PassData>(
            "WritePooledTexture",
            RenderGraphPassType::Graphics,
            [texture](RenderGraphBuilder& builder, PassData& data) {
                data.output = builder.Write(texture);
            },
            [](const PassData&, RHICommandContext&) {});
        const RHIAccessSnapshot shaderReadAccess = MakeRHIAccessSnapshot(
            RHIResourceState::ShaderResource,
            RHIShaderStage::Pixel,
            GPUQueueDomain::Graphics);
        graph.SetExportAccess(texture, shaderReadAccess);
        RenderGraphValidationAccess::Compile(graph);
        FakeCommandContext ctx;
        RenderGraphValidationAccess::Execute(graph, ctx);
        return ctx.textureBarriers;
    };

    pool.BeginFrame();
    RenderGraphValidationAccess::Reset(graph);
    const auto firstFrameBarriers = buildFrame();
    pool.EndFrame();

    EXPECT_EQ(1u, device.createTextureCount);
    EXPECT_EQ(1u, pool.GetStats().textureMisses);
    EXPECT_EQ(0u, pool.GetStats().textureHits);

    pool.BeginFrame();
    RenderGraphValidationAccess::Reset(graph);
    const auto secondFrameBarriers = buildFrame();
    pool.EndFrame();

    EXPECT_EQ(1u, device.createTextureCount);
    EXPECT_EQ(1u, pool.GetStats().textureHits);
    EXPECT_EQ(0u, pool.GetStats().textureMisses);
    ASSERT_FALSE(firstFrameBarriers.empty());
    ASSERT_FALSE(secondFrameBarriers.empty());
    EXPECT_EQ(firstFrameBarriers.front().accessBefore.layout,
              RHIResourceLayout::Undefined);
    EXPECT_EQ(secondFrameBarriers.front().accessBefore.layout,
              RHIResourceLayout::Undefined);
    EXPECT_EQ(secondFrameBarriers.front().accessBefore.contentValidity,
              RHIContentValidity::Invalid);

    RenderGraphValidationAccess::Reset(graph);
    pool.Shutdown();
}

TEST(RenderGraphValidation, TransientBufferLeasePreservesRangeSnapshot)
{
    FakeDevice device;
    TransientResourcePool pool;
    pool.Initialize(&device);

    RHIBufferDesc desc;
    desc.size = 4096;
    desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;

    pool.BeginFrame();
    TransientBufferLease first = pool.AcquireBufferLease(desc);
    ASSERT_TRUE(first);
    EXPECT_FALSE(first.reused);

    RHIBufferAccessSnapshot finalAccess = MakeRHIBufferAccessSnapshot(
        RHIResourceState::ShaderResource,
        RHIShaderStage::Compute,
        GPUQueueDomain::Compute,
        RHIContentValidity::Valid);
    finalAccess.rangeOverrides.push_back({
        1024,
        1024,
        MakeRHIAccessSnapshot(RHIResourceState::UnorderedAccess,
                              RHIShaderStage::Compute,
                              GPUQueueDomain::Compute,
                              RHIContentValidity::Valid)});
    pool.ReleaseBuffer(first.buffer, finalAccess);
    pool.EndFrame();

    pool.BeginFrame();
    TransientBufferLease second = pool.AcquireBufferLease(desc);
    ASSERT_TRUE(second);
    EXPECT_TRUE(second.reused);
    EXPECT_EQ(second.buffer, first.buffer);
    EXPECT_EQ(second.accessSnapshot, finalAccess);
    pool.ReleaseBuffer(second.buffer, second.accessSnapshot);
    pool.EndFrame();
    pool.Shutdown();
}

TEST(RenderGraphValidation, TransientTexturePoolSeparatesOptimizedClearIdentity)
{
    FakeDevice device;
    TransientResourcePool pool;
    pool.Initialize(&device);

    RHITextureDesc firstDesc = RHITextureDesc::RenderTarget(
        64, 64, RHIFormat::RGBA16_FLOAT);
    firstDesc.SetOptimizedClearColor({0.1f, 0.1f, 0.15f, 1.0f});
    RHITextureDesc secondDesc = firstDesc;
    secondDesc.SetOptimizedClearColor({0.0f, 0.0f, 0.0f, 1.0f});

    pool.BeginFrame();
    TransientTextureLease first = pool.AcquireTextureLease(firstDesc);
    ASSERT_TRUE(first);
    EXPECT_FALSE(first.reused);
    pool.ReleaseTexture(first.texture, first.accessSnapshot);

    TransientTextureLease second = pool.AcquireTextureLease(secondDesc);
    ASSERT_TRUE(second);
    EXPECT_FALSE(second.reused);
    EXPECT_NE(second.texture, first.texture);
    EXPECT_EQ(device.createTextureCount, 2u);
    pool.ReleaseTexture(second.texture, second.accessSnapshot);
    pool.EndFrame();
    pool.Shutdown();
}

TEST(RenderGraphValidation, TransientBudgetChargesOnlyPhysicalSlotsRequested)
{
    FakeDevice device;
    device.MutableCapabilities().supportsExplicitAliasingBarriers = true;
    constexpr uint64 bytes = 65536;
    auto budget = std::make_shared<RenderWorkBudget>(RenderWorkBudgetLimits{.device = 3 * bytes});
    TransientResourcePool pool;
    pool.Initialize(&device, nullptr, nullptr, 2, budget);
    pool.BeginFrame();
    auto desc = RHITextureDesc::RenderTarget(16, 16, RHIFormat::RGBA8_UNORM);
    desc.debugName = "NotAWorkClass";
    auto light = pool.AcquireTextureLease(desc, RenderWorkClass::Lighting);
    ASSERT_TRUE(light);
    EXPECT_EQ(device.createTextureCount, 1u);
    ASSERT_TRUE(light.AbortUnsubmitted());
    desc.debugName = "Shadow";
    auto reused = pool.AcquireTextureLeaseFromGraphicsBoundary(desc, RenderWorkClass::Lighting);
    ASSERT_TRUE(reused);
    EXPECT_TRUE(reused.reused);
    EXPECT_EQ(device.textureMemoryRequirementQueryCount, 1u);
    auto second = pool.AcquireTextureLease(desc, RenderWorkClass::Lighting);
    ASSERT_TRUE(second);
    EXPECT_FALSE(second.reused);
    auto shadow = pool.AcquireTextureLease(desc, RenderWorkClass::Shadow);
    ASSERT_TRUE(shadow);
    EXPECT_FALSE(shadow.reused);
    EXPECT_FALSE(pool.AcquireTextureLease(desc));
    ASSERT_TRUE(shadow.AbortUnsubmitted());
    ASSERT_TRUE(second.AbortUnsubmitted());
    ASSERT_TRUE(reused.AbortUnsubmitted());
    EXPECT_EQ(device.textureCreateAttemptCount, 3u);
    pool.EndFrame();
    EXPECT_EQ(pool.GetStats().budgetRequirementBytes, 3 * bytes);
    EXPECT_EQ(pool.GetStats().budgetEstimatedBytes, 0u);
    EXPECT_EQ(pool.GetStats().budgetReserveSkips, 3u);
    EXPECT_EQ(pool.GetStats().budgetRejections, 1u);
    const auto charges = budget->GetSnapshot();
    EXPECT_EQ(charges.activeLeases, 3u);
    EXPECT_EQ(charges.byClass[static_cast<size_t>(RenderWorkClass::Lighting)].resident, 2 * bytes);
    EXPECT_EQ(charges.byClass[static_cast<size_t>(RenderWorkClass::Shadow)].resident, bytes);
    pool.EvictUnused(0);
    EXPECT_EQ(budget->GetSnapshot().used, RenderWorkBytes{});
    EXPECT_EQ(pool.GetStats().budgetRequirementBytes, 0u);
    EXPECT_EQ(pool.GetStats().budgetEstimatedBytes, 0u);
    pool.Shutdown();
}

TEST(RenderGraphValidation, TransientBufferBudgetReclaimsFreeSlotsAndRejectsStaleSlots)
{
    FakeDevice device;
    auto budget = std::make_shared<RenderWorkBudget>(RenderWorkBudgetLimits{.device = 512});
    TransientResourcePool pool;
    pool.Initialize(&device, nullptr, nullptr, 3, budget);
    RHIBufferDesc desc;
    desc.size = 256;
    desc.usage = RHIBufferUsage::UnorderedAccess;
    auto first = pool.AcquireBufferLease(desc);
    EXPECT_EQ(device.createBufferCount, 1u);
    auto second = pool.AcquireBufferLease(desc);
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    EXPECT_FALSE(second.reused);
    EXPECT_EQ(device.createBufferCount, 2u);
    EXPECT_EQ(device.bufferMemoryRequirementQueryCount, 2u);
    EXPECT_FALSE(pool.AcquireBufferLease(desc, RenderWorkClass::Shadow));
    ASSERT_TRUE(first.AbortUnsubmitted());
    auto shadow = pool.AcquireBufferLease(desc, RenderWorkClass::Shadow);
    ASSERT_TRUE(shadow);
    EXPECT_FALSE(shadow.reused);
    EXPECT_EQ(device.createBufferCount, 3u);
    EXPECT_EQ(budget->GetSnapshot().byClass[static_cast<size_t>(RenderWorkClass::Shadow)].resident, 256u);
    ASSERT_TRUE(shadow.AbortUnsubmitted());
    ASSERT_TRUE(second.AbortUnsubmitted());
    pool.EndFrame();
    EXPECT_EQ(pool.GetStats().budgetEstimatedBytes, 512u);
    EXPECT_EQ(pool.GetStats().budgetReserveSkips, 6u);
    EXPECT_EQ(budget->GetSnapshot().activeLeases, 2u);
    budget->Invalidate();
    RenderWorkLease current;
    ASSERT_EQ(budget->TryAcquire(RenderWorkClass::Geometry, {.resident = 64}, current),
              RenderBudgetResult::Accepted);
    EXPECT_FALSE(pool.AcquireBufferLease(desc));
    EXPECT_EQ(pool.GetStats().budgetEstimatedBytes, 0u);
    pool.Shutdown();
    EXPECT_EQ(budget->GetSnapshot().used.resident, 64u);
}

TEST(RenderGraphValidation, BufferHashCollisionRequiresExactPhysicalDescriptor)
{
    // These two sizes collide under HashBufferDesc for the default heap,
    // ShaderResource usage and zero stride. A lookup hash cannot prove size.
    for (const bool budgeted : {false, true})
    {
        SCOPED_TRACE(budgeted);
        FakeDevice device;
        TransientResourcePool pool;
        auto budget = std::make_shared<RenderWorkBudget>(RenderWorkBudgetLimits{.device = 1016});
        pool.Initialize(&device, nullptr, nullptr, 1, budgeted ? budget : nullptr);
        RHIBufferDesc desc;
        desc.size = 1016;
        desc.usage = RHIBufferUsage::ShaderResource;
        auto small = pool.AcquireBufferLease(desc);
        ASSERT_TRUE(small);
        ASSERT_TRUE(small.AbortUnsubmitted());
        desc.size = 1020;
        auto large = pool.AcquireBufferLease(desc);
        if (budgeted)
        {
            EXPECT_FALSE(large);
            EXPECT_EQ(device.createBufferCount, 1u);
            EXPECT_EQ(budget->GetSnapshot().used.resident, 1016u);
        }
        else
        {
            ASSERT_TRUE(large);
            EXPECT_FALSE(large.reused);
            EXPECT_EQ(large.buffer->GetSize(), 1020u);
            ASSERT_TRUE(large.AbortUnsubmitted());
        }
        desc.size = 1016;
        desc.debugName = "Renamed";
        auto reused = pool.AcquireBufferLease(desc);
        ASSERT_TRUE(reused);
        EXPECT_TRUE(reused.reused);
        EXPECT_EQ(reused.buffer->GetSize(), 1016u);
        ASSERT_TRUE(reused.AbortUnsubmitted());
        pool.Shutdown();
    }
}

TEST(RenderGraphValidation, TransientBudgetRejectsOverflowAndRefundsFailedCreation)
{
    FakeDevice device;
    auto budget = std::make_shared<RenderWorkBudget>();
    TransientResourcePool pool;
    pool.Initialize(&device, nullptr, nullptr, 1, budget);
    constexpr uint32 maximum = std::numeric_limits<uint32>::max();
    EXPECT_FALSE(pool.AcquireTextureLease(
        RHITextureDesc::RenderTarget(maximum, maximum, RHIFormat::RGBA16_FLOAT)));
    EXPECT_EQ(device.textureCreateAttemptCount, 0u);
    EXPECT_EQ(device.textureMemoryRequirementQueryCount, 0u);
    auto desc = RHITextureDesc::Texture2D(8, 8, RHIFormat::RGBA8_UNORM);
    desc.dimension = RHITextureDimension::TextureCube;
    desc.mipLevels = 2;
    device.failTextureCreationAfter = 0;
    EXPECT_FALSE(pool.AcquireTextureLease(desc));
    EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
    constexpr uint64 expected = (8 * 8 + 4 * 4) * 6 * 4;
    EXPECT_EQ(budget->GetSnapshot().peakDevice, expected);
    device.failTextureCreationAfter = 1;
    auto cube = pool.AcquireTextureLease(desc);
    ASSERT_TRUE(cube);
    ASSERT_TRUE(cube.AbortUnsubmitted());
    pool.EndFrame();
    EXPECT_EQ(pool.GetStats().budgetEstimatedBytes, expected);
    pool.EvictUnused(0);
    EXPECT_EQ(pool.GetStats().budgetEstimatedBytes, 0u);
    EXPECT_EQ(budget->GetSnapshot().used.resident, 0u);
    pool.Shutdown();
    EXPECT_EQ(budget->GetSnapshot().used.resident, 0u);
}

TEST(RenderGraphValidation, BudgetedGraphRejectsUnchargedFallbackAndAliasHeaps)
{
    for (const bool alias : {false, true})
    for (const uint64 limit : {0ull, 65536ull, 131072ull})
    {
        SCOPED_TRACE(alias);
        SCOPED_TRACE(limit);
        FakeDevice device;
        device.MutableCapabilities().supportsExplicitAliasingBarriers = true;
        auto budget = std::make_shared<RenderWorkBudget>(RenderWorkBudgetLimits{.device = limit});
        TransientResourcePool pool;
        pool.Initialize(&device, nullptr, nullptr, 2, budget);
        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &device);
        RenderGraphValidationAccess::SetTransientResourcePool(graph, &pool);
        RenderGraphValidationAccess::SetMemoryAliasingEnabled(graph, alias);
        const auto target = graph.CreateTexture(
            RHITextureDesc::RenderTarget(16, 16, RHIFormat::RGBA8_UNORM), RenderWorkClass::Lighting);
        RHIBufferDesc desc;
        desc.size = 256;
        desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
        desc.stride = 16;
        const auto buffer = graph.CreateBuffer(desc, RenderWorkClass::Shadow);
        struct Data { RGTextureHandle color; RGBufferHandle work; };
        bool executed = false;
        graph.AddPass<Data>("BudgetedOutputs", RenderGraphPassType::Graphics,
            [=](RenderGraphBuilder& builder, Data& data)
            {
                data.color = builder.Write(target, RHIResourceState::RenderTarget);
                data.work = builder.Write(buffer, RHIResourceState::UnorderedAccess);
            },
            [&executed](const Data&, RenderGraphPassContext&) { executed = true; });
        graph.SetExportState(target, RHIResourceState::ShaderResource);
        graph.SetExportState(buffer, RHIResourceState::ShaderResource);
        RenderGraphValidationAccess::Compile(graph);
        ASSERT_TRUE(graph.GetCompileStats().compileValid);
        EXPECT_EQ(device.textureMemoryRequirementQueryCount, 0u);
        EXPECT_EQ(device.bufferMemoryRequirementQueryCount, 0u);
        FakeCommandContext context;
        RenderGraphValidationAccess::Execute(graph, context);
        auto execution = RenderGraphValidationAccess::TakeExecution(graph);
        const bool success = !alias && limit == 131072;
        EXPECT_EQ(executed, success);
        ASSERT_EQ(static_cast<bool>(execution), success);
        EXPECT_EQ(device.textureCreateAttemptCount, !alias && limit >= 65536 ? 1u : 0u);
        EXPECT_EQ(device.createBufferCount, success ? 1u : 0u);
        EXPECT_EQ(device.createPlacedTextureCount, 0u);
        EXPECT_EQ(device.createPlacedBufferCount, 0u);
        if (success)
        {
            const auto charges = budget->GetSnapshot();
            EXPECT_EQ(charges.byClass[static_cast<size_t>(RenderWorkClass::Lighting)].resident, 65536u);
            EXPECT_EQ(charges.byClass[static_cast<size_t>(RenderWorkClass::Shadow)].resident, 65536u);
            EXPECT_TRUE(execution.AbortUnsubmitted());
        }
        EXPECT_EQ(pool.GetStats().recordingTextureLeases, 0u);
        EXPECT_EQ(pool.GetStats().recordingBufferLeases, 0u);
        EXPECT_EQ(budget->GetSnapshot().used.resident, alias ? 0u : limit);
        if (!alias && limit == 65536)
        {
            // The failed graph returned its one physical texture to the pool.
            // Raising the limit allows a retry without another texture allocation.
            budget->SetLimits({.device = 131072});
            RenderGraphValidationAccess::Execute(graph, context);
            auto retry = RenderGraphValidationAccess::TakeExecution(graph);
            ASSERT_TRUE(retry);
            EXPECT_TRUE(executed);
            EXPECT_EQ(device.textureCreateAttemptCount, 1u);
            EXPECT_EQ(device.createBufferCount, 1u);
            EXPECT_EQ(budget->GetSnapshot().used.resident, 131072u);
            EXPECT_TRUE(retry.AbortUnsubmitted());
        }
        RenderGraphValidationAccess::Reset(graph);
        pool.Shutdown();
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
    }
}

TEST(RenderGraphValidation, BudgetPressureRespectsPendingSubmissionAndReclaimsAfterCompletion)
{
    FakeDevice device;
    device.EnableTimelineRetirement();
    device.deferTimelineSignals = true;
    RenderSubmissionTracker tracker;
    ASSERT_TRUE(tracker.Initialize(&device));
    RenderRetirementQueue queue;
    ASSERT_TRUE(queue.Initialize(&tracker));
    auto budget = std::make_shared<RenderWorkBudget>(RenderWorkBudgetLimits{.device = 1024});
    TransientResourcePool pool;
    pool.Initialize(&device, &tracker, &queue, 2, budget);
    auto light = pool.AcquireTextureLease(
        RHITextureDesc::RenderTarget(16, 16, RHIFormat::RGBA8_UNORM), RenderWorkClass::Lighting);
    ASSERT_TRUE(light);
    FakeCommandContext context;
    const auto point = tracker.Submit(&context);
    GPUCompletionToken token;
    ASSERT_TRUE(InsertGPUCompletionPoint(token, point));
    ASSERT_TRUE(light.Commit(token, {}));
    RHIBufferDesc desc;
    desc.size = 1024;
    desc.usage = RHIBufferUsage::ShaderResource;
    EXPECT_FALSE(pool.AcquireBufferLease(desc, RenderWorkClass::Shadow));
    EXPECT_EQ(pool.GetStats().inFlightTextureLeases, 1u);
    EXPECT_EQ(queue.GetDiagnostics().entryCount, 0u);
    EXPECT_EQ(device.waitIdleCount, 0u);
    ASSERT_TRUE(device.deferredFence);
    device.deferredFence->Signal(point.value);
    auto shadow = pool.AcquireBufferLease(desc, RenderWorkClass::Shadow);
    ASSERT_TRUE(shadow);
    EXPECT_EQ(pool.GetStats().inFlightTextureLeases, 0u);
    EXPECT_EQ(pool.GetStats().budgetEstimatedBytes, 1024u);
    EXPECT_EQ(budget->GetSnapshot().activeLeases, 1u);
    EXPECT_EQ(budget->GetSnapshot().byClass[static_cast<size_t>(RenderWorkClass::Lighting)].resident, 0u);
    ASSERT_TRUE(shadow.AbortUnsubmitted());
    pool.Shutdown();
    tracker.Shutdown();
}

TEST(RenderGraphValidation, BudgetedRetirementWaitsForEveryDomainOrDeviceLoss)
{
    for (const bool lost : {false, true})
    {
        SCOPED_TRACE(lost);
        FakeDevice device;
        device.EnableTimelineRetirement();
        device.deferTimelineSignals = true;
        RenderSubmissionTracker tracker;
        ASSERT_TRUE(tracker.Initialize(&device));
        RenderRetirementQueue queue;
        ASSERT_TRUE(queue.Initialize(&tracker));
        auto budget = std::make_shared<RenderWorkBudget>();
        TransientResourcePool pool;
        pool.Initialize(&device, &tracker, &queue, 1, budget);
        auto texture = pool.AcquireTextureLease(
            RHITextureDesc::RenderTarget(16, 16, RHIFormat::RGBA8_UNORM), RenderWorkClass::Shadow);
        RHIBufferDesc desc;
        desc.size = 256;
        desc.usage = RHIBufferUsage::UnorderedAccess;
        auto buffer = pool.AcquireBufferLease(desc, RenderWorkClass::Lighting);
        ASSERT_TRUE(texture);
        ASSERT_TRUE(buffer);
        FakeCommandContext graphics;
        FakeCommandContext compute(RHICommandQueueType::Compute);
        const auto first = tracker.Submit(&graphics);
        auto graphicsFence = device.deferredFence;
        const auto second = tracker.Submit(&compute);
        auto computeFence = device.deferredFence;
        GPUCompletionToken token;
        ASSERT_TRUE(InsertGPUCompletionPoint(token, first));
        ASSERT_TRUE(InsertGPUCompletionPoint(token, second));
        ASSERT_EQ(token.count, 2u);
        ASSERT_TRUE(texture.Commit(token, {}));
        ASSERT_TRUE(buffer.Commit(token, {}));
        constexpr uint64 bytes = 16 * 16 * 4 + 256;
        EXPECT_EQ(budget->GetSnapshot().used.resident, bytes);
        budget->SetLimits({.device = 0});
        if (lost)
            pool.Shutdown();
        else
            pool.EvictUnused(0);
        EXPECT_EQ(budget->GetSnapshot().used.resident, 0u);
        EXPECT_EQ(budget->GetSnapshot().used.retiring, bytes);
        graphicsFence->Signal(first.value);
        EXPECT_EQ(queue.Poll(), GPUCompletionStatus::Pending);
        EXPECT_EQ(budget->GetSnapshot().used.retiring, bytes);
        if (lost)
        {
            tracker.MarkDeviceLost();
            EXPECT_EQ(queue.Poll(), GPUCompletionStatus::Lost);
            EXPECT_EQ(budget->GetSnapshot().used.retiring, bytes);
            EXPECT_EQ(queue.ForceDeviceLostTeardown(), GPUCompletionStatus::Lost);
        }
        else
        {
            computeFence->Signal(second.value);
            EXPECT_EQ(queue.Poll(), GPUCompletionStatus::Completed);
        }
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
        pool.Shutdown();
        tracker.Shutdown();
    }
}

TEST(RenderGraphValidation, TransientLeaseIsMoveOnlyGenerationSafeAndAbortable)
{
    static_assert(!std::is_copy_constructible_v<TransientTextureLease>);
    static_assert(!std::is_copy_assignable_v<TransientTextureLease>);
    static_assert(!std::is_copy_constructible_v<TransientBufferLease>);
    static_assert(!std::is_copy_assignable_v<TransientBufferLease>);

    FakeDevice device;
    TransientResourcePool pool;
    pool.Initialize(&device);
    pool.BeginFrame();

    const RHITextureDesc desc = RHITextureDesc::RenderTarget(
        64, 64, RHIFormat::RGBA8_UNORM);
    TransientTextureLease first = pool.AcquireTextureLease(desc);
    ASSERT_TRUE(first);
    const uint64 firstSlot = first.GetSlotId();
    const uint32 firstGeneration = first.GetGeneration();
    RHITexture* firstTexture = first.texture;
    EXPECT_EQ(pool.GetStats().recordingTextureLeases, 1u);

    TransientTextureLease moved = std::move(first);
    EXPECT_FALSE(first);
    ASSERT_TRUE(moved);
    EXPECT_TRUE(moved.AbortUnsubmitted());
    EXPECT_FALSE(moved.AbortUnsubmitted());
    EXPECT_EQ(pool.GetStats().recordingTextureLeases, 0u);
    EXPECT_EQ(pool.GetStats().leaseAbortCount, 1u);

    TransientTextureLease reused = pool.AcquireTextureLease(desc);
    ASSERT_TRUE(reused);
    EXPECT_TRUE(reused.reused);
    EXPECT_EQ(reused.texture, firstTexture);
    EXPECT_EQ(reused.GetSlotId(), firstSlot);
    EXPECT_NE(reused.GetGeneration(), firstGeneration);
    EXPECT_TRUE(reused.AbortUnsubmitted());
    pool.EndFrame();
    pool.Shutdown();
}

TEST(RenderGraphValidation, TransientBufferLeaseIsGenerationSafeAndAbortable)
{
    FakeDevice device;
    TransientResourcePool pool;
    pool.Initialize(&device);
    pool.BeginFrame();

    RHIBufferDesc desc;
    desc.size = 4096;
    desc.usage = RHIBufferUsage::Structured |
                 RHIBufferUsage::UnorderedAccess;
    TransientBufferLease first = pool.AcquireBufferLease(desc);
    ASSERT_TRUE(first);
    const uint64 firstSlot = first.GetSlotId();
    const uint32 firstGeneration = first.GetGeneration();
    RHIBuffer* firstBuffer = first.buffer;
    EXPECT_TRUE(first.AbortUnsubmitted());
    EXPECT_FALSE(first.AbortUnsubmitted());

    TransientBufferLease reused = pool.AcquireBufferLease(desc);
    ASSERT_TRUE(reused);
    EXPECT_TRUE(reused.reused);
    EXPECT_EQ(reused.buffer, firstBuffer);
    EXPECT_EQ(reused.GetSlotId(), firstSlot);
    EXPECT_NE(reused.GetGeneration(), firstGeneration);
    EXPECT_TRUE(reused.AbortUnsubmitted());
    EXPECT_EQ(pool.GetStats().recordingBufferLeases, 0u);
    pool.EndFrame();
    pool.Shutdown();
}

TEST(RenderGraphValidation, DeviceLostLeaseNeverReturnsToFreePool)
{
    FakeDevice device;
    TransientResourcePool pool;
    pool.Initialize(&device);
    pool.BeginFrame();

    const RHITextureDesc desc = RHITextureDesc::RenderTarget(
        64, 64, RHIFormat::RGBA8_UNORM);
    TransientTextureLease lost = pool.AcquireTextureLease(desc);
    ASSERT_TRUE(lost);
    RHITexture* lostTexture = lost.texture;
    EXPECT_TRUE(lost.MarkDeviceLost());
    EXPECT_EQ(pool.GetStats().leaseDeviceLostCount, 1u);
    EXPECT_EQ(pool.GetStats().recordingTextureLeases, 0u);

    TransientTextureLease replacement = pool.AcquireTextureLease(desc);
    ASSERT_TRUE(replacement);
    EXPECT_FALSE(replacement.reused);
    EXPECT_NE(replacement.texture, lostTexture);
    EXPECT_EQ(device.createTextureCount, 2u);
    EXPECT_TRUE(replacement.AbortUnsubmitted());
    pool.EndFrame();
    pool.Shutdown();
}

TEST(RenderGraphValidation, AgedTransientSlotsKeepExactCompletionOwnershipWithAndWithoutRetirementQueue)
{
    for (const bool useQueue : {false, true})
    {
        SCOPED_TRACE(useQueue);
        FakeDevice device;
        device.EnableTimelineRetirement();
        device.deferTimelineSignals = true;
        RenderSubmissionTracker tracker;
        ASSERT_TRUE(tracker.Initialize(&device));
        RenderRetirementQueue queue;
        if (useQueue)
            ASSERT_TRUE(queue.Initialize(&tracker));
        TransientResourcePool pool;
        pool.Initialize(&device, &tracker, useQueue ? &queue : nullptr);
        pool.BeginFrame();
        const auto desc = RHITextureDesc::RenderTarget(64, 64, RHIFormat::RGBA16_FLOAT);
        auto texture = pool.AcquireTextureLease(desc);
        ASSERT_TRUE(texture);
        RHITextureViewDesc viewDesc;
        viewDesc.type = RHITextureViewType::ShaderResource;
        viewDesc.format = desc.format;
        viewDesc.subresourceRange = RHISubresourceRange::All();
        RHITextureViewRef view = texture.GetOrCreateView(viewDesc);
        ASSERT_TRUE(view);
        RHIBufferDesc bufferDesc;
        bufferDesc.size = 512;
        bufferDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
        auto buffer = pool.AcquireBufferLease(bufferDesc);
        ASSERT_TRUE(buffer);
        RHITextureRef observedTexture(texture.texture);
        RHIBufferRef observedBuffer(buffer.buffer);
        FakeCommandContext context;
        const auto texturePoint = tracker.Submit(&context);
        const auto bufferPoint = tracker.Submit(&context);
        ASSERT_TRUE(device.deferredFence);
        ASSERT_LT(texturePoint.value, bufferPoint.value);
        GPUCompletionToken textureCompletion;
        GPUCompletionToken bufferCompletion;
        ASSERT_TRUE(InsertGPUCompletionPoint(textureCompletion, texturePoint));
        ASSERT_TRUE(InsertGPUCompletionPoint(bufferCompletion, bufferPoint));
        ASSERT_TRUE(texture.Commit(textureCompletion, MakeRHITextureAccessSnapshot(
            RHIResourceState::ShaderResource, RHIShaderStage::Pixel,
            GPUQueueDomain::Graphics, RHIContentValidity::Valid)));
        ASSERT_TRUE(buffer.Commit(bufferCompletion, MakeRHIBufferAccessSnapshot(
            RHIResourceState::ShaderResource, RHIShaderStage::Pixel,
            GPUQueueDomain::Graphics, RHIContentValidity::Valid)));
        pool.EndFrame();

        const auto evict = [&pool]()
        {
            pool.BeginFrame();
            pool.EvictUnused(3U);
            pool.EndFrame();
        };
        for (uint32 frame = 0; frame < 5; ++frame)
            evict();
        EXPECT_EQ(tracker.Query(texturePoint), GPUCompletionStatus::Pending);
        EXPECT_EQ(tracker.Query(bufferPoint), GPUCompletionStatus::Pending);
        const uint32 retainedSlots = useQueue ? 0U : 1U;
        EXPECT_EQ(pool.GetStats().texturePoolSize, retainedSlots);
        EXPECT_EQ(pool.GetStats().textureViewCount, retainedSlots);
        EXPECT_EQ(pool.GetStats().bufferPoolSize, retainedSlots);
        EXPECT_EQ(pool.GetStats().inFlightTextureLeases, retainedSlots);
        EXPECT_EQ(pool.GetStats().inFlightBufferLeases, retainedSlots);
        if (useQueue)
        {
            EXPECT_EQ(queue.Poll(), GPUCompletionStatus::Pending);
            EXPECT_EQ(queue.GetDiagnostics().entryCount, 3U);
        }
        EXPECT_EQ(view->GetRefCount(), 2U);
        EXPECT_EQ(observedTexture->GetRefCount(), 3U);
        EXPECT_EQ(observedBuffer->GetRefCount(), 2U);

        device.deferredFence->Signal(texturePoint.value);
        evict();
        if (useQueue)
        {
            EXPECT_EQ(queue.Poll(), GPUCompletionStatus::Pending);
            EXPECT_EQ(queue.GetDiagnostics().entryCount, 1U);
        }
        EXPECT_EQ(pool.GetStats().texturePoolSize, 0U);
        EXPECT_EQ(pool.GetStats().textureViewCount, 0U);
        EXPECT_EQ(pool.GetStats().inFlightTextureLeases, 0U);
        EXPECT_EQ(view->GetRefCount(), 1U);
        view.Reset();
        EXPECT_EQ(observedTexture->GetRefCount(), 1U);
        EXPECT_EQ(tracker.Query(bufferPoint), GPUCompletionStatus::Pending);
        EXPECT_EQ(pool.GetStats().bufferPoolSize, retainedSlots);
        EXPECT_EQ(observedBuffer->GetRefCount(), 2U);

        device.deferredFence->Signal(bufferPoint.value);
        evict();
        if (useQueue)
        {
            EXPECT_EQ(queue.Poll(), GPUCompletionStatus::Completed);
            EXPECT_EQ(queue.GetDiagnostics().entryCount, 0U);
        }
        EXPECT_EQ(pool.GetStats().bufferPoolSize, 0U);
        EXPECT_EQ(pool.GetStats().inFlightBufferLeases, 0U);
        EXPECT_EQ(observedBuffer->GetRefCount(), 1U);
        pool.Shutdown();
        tracker.Shutdown();
    }
}

TEST(RenderGraphValidation, TransientPoolShutdownWithoutQueueWaitsForPendingSubmission)
{
    FakeDevice device;
    device.EnableTimelineRetirement();
    device.deferTimelineSignals = true;
    RenderSubmissionTracker tracker;
    ASSERT_TRUE(tracker.Initialize(&device));
    TransientResourcePool pool;
    pool.Initialize(&device, &tracker);
    pool.BeginFrame();
    auto lease = pool.AcquireTextureLease(
        RHITextureDesc::RenderTarget(64, 64, RHIFormat::RGBA16_FLOAT));
    ASSERT_TRUE(lease);
    FakeCommandContext context;
    const auto point = tracker.Submit(&context);
    GPUCompletionToken token;
    ASSERT_TRUE(InsertGPUCompletionPoint(token, point));
    ASSERT_TRUE(lease.Commit(token, lease.accessSnapshot));
    pool.EndFrame();
    ASSERT_EQ(tracker.Query(point), GPUCompletionStatus::Pending);
    pool.Shutdown();
    EXPECT_EQ(tracker.Query(point), GPUCompletionStatus::Completed);
    tracker.Shutdown();
}

TEST(RenderGraphValidation, TransientLeaseRequiresExactCompletionBeforeReuse)
{
    FakeDevice device;
    TransientResourcePool pool;
    pool.Initialize(&device);
    pool.BeginFrame();

    const RHITextureDesc desc = RHITextureDesc::RenderTarget(
        64, 64, RHIFormat::RGBA8_UNORM);
    TransientTextureLease first = pool.AcquireTextureLease(desc);
    ASSERT_TRUE(first);

    const GPUCompletionToken emptyCompletion;
    EXPECT_FALSE(first.CanCommit(emptyCompletion));
    EXPECT_FALSE(first.Commit(emptyCompletion, first.accessSnapshot));
    EXPECT_EQ(pool.GetStats().recordingTextureLeases, 1u);

    GPUCompletionToken completion;
    ASSERT_TRUE(InsertGPUCompletionPoint(
        completion, {GPUQueueDomain::Graphics, 7u}));
    ASSERT_TRUE(first.CanCommit(completion));
    RHITextureRef observed(first.texture);
    const RHITextureAccessSnapshot finalAccess =
        MakeRHITextureAccessSnapshot(
            RHIResourceState::ShaderResource,
            RHIShaderStage::Pixel,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Valid);
    EXPECT_TRUE(first.Commit(completion, finalAccess));
    EXPECT_EQ(pool.GetStats().recordingTextureLeases, 0u);
    EXPECT_EQ(pool.GetStats().inFlightTextureLeases, 1u);
    EXPECT_EQ(pool.GetStats().leaseCommitCount, 1u);

    // No tracker can prove token 7 complete, so the in-flight slot is not
    // reusable and a distinct physical texture must be allocated.
    TransientTextureLease second = pool.AcquireTextureLease(desc);
    ASSERT_TRUE(second);
    EXPECT_FALSE(second.reused);
    EXPECT_EQ(device.createTextureCount, 2u);
    EXPECT_TRUE(second.AbortUnsubmitted());
    pool.EndFrame();
    EXPECT_EQ(device.waitIdleCount, 0u);
    device.textureObservedAtIdle = observed.Get();
    pool.Shutdown();
    EXPECT_EQ(device.waitIdleCount, 1u);
    EXPECT_EQ(device.textureReferencesAtIdle, 2u);
    EXPECT_EQ(observed->GetRefCount(), 1u);
    device.textureObservedAtIdle = nullptr;
    pool.Initialize(&device);
    pool.Shutdown();
    EXPECT_EQ(device.waitIdleCount, 1u);
}

TEST(RenderGraphValidation, RenderGraphExecutionAbortReturnsEveryLease)
{
    FakeDevice device;
    TransientResourcePool pool;
    pool.Initialize(&device);
    pool.BeginFrame();

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RenderGraphValidationAccess::SetTransientResourcePool(graph, &pool);
    const RGTextureHandle texture = graph.CreateTexture(
        RHITextureDesc::RenderTarget(
            64, 64, RHIFormat::RGBA8_UNORM));
    struct PassData
    {
        RGTextureHandle output;
    };
    graph.AddPass<PassData>(
        "AbortExecution",
        RenderGraphPassType::Graphics,
        [texture](RenderGraphBuilder& builder, PassData& data)
        {
            data.output = builder.Write(texture);
        },
        [](const PassData&, RHICommandContext&) {});
    graph.SetExportState(texture, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    FakeCommandContext context;
    RenderGraphValidationAccess::Execute(graph, context);
    RHITexture* physicalTexture = RenderGraphValidationAccess::GetTexture(graph, texture);
    ASSERT_NE(physicalTexture, nullptr);
    EXPECT_EQ(pool.GetStats().recordingTextureLeases, 1u);

    RenderGraphExecution execution = RenderGraphValidationAccess::TakeExecution(graph);
    ASSERT_TRUE(execution);
    EXPECT_EQ(execution.GetState(), RenderGraphExecutionState::Recorded);
    EXPECT_TRUE(execution.AbortUnsubmitted());
    EXPECT_EQ(execution.GetState(),
              RenderGraphExecutionState::AbortUnsubmitted);
    EXPECT_EQ(pool.GetStats().recordingTextureLeases, 0u);

    TransientTextureLease reused = pool.AcquireTextureLease(
        RHITextureDesc::RenderTarget(
            64, 64, RHIFormat::RGBA8_UNORM));
    ASSERT_TRUE(reused);
    EXPECT_TRUE(reused.reused);
    EXPECT_EQ(reused.texture, physicalTexture);
    EXPECT_EQ(reused.accessSnapshot.uniformAccess.layout,
              RHIResourceLayout::Undefined);
    EXPECT_TRUE(reused.AbortUnsubmitted());

    RenderGraphValidationAccess::Reset(graph);
    pool.EndFrame();
    pool.Shutdown();
}

TEST(RenderGraphValidation, PartialPhysicalRealizationRollsBackAllLeases)
{
    FakeDevice device;
    device.failTextureCreationAfter = 1u;
    TransientResourcePool pool;
    pool.Initialize(&device);
    pool.BeginFrame();

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RenderGraphValidationAccess::SetTransientResourcePool(graph, &pool);
    const RGTextureHandle first = graph.CreateTexture(
        RHITextureDesc::RenderTarget(
            64, 64, RHIFormat::RGBA8_UNORM));
    const RGTextureHandle second = graph.CreateTexture(
        RHITextureDesc::RenderTarget(
            128, 128, RHIFormat::RGBA8_UNORM));
    struct PassData
    {
        RGTextureHandle first;
        RGTextureHandle second;
    };
    graph.AddPass<PassData>(
        "FailSecondRealization",
        RenderGraphPassType::Graphics,
        [first, second](RenderGraphBuilder& builder, PassData& data)
        {
            data.first = builder.Write(first);
            data.second = builder.Write(second);
        },
        [](const PassData&, RHICommandContext&) {});
    graph.SetExportState(first, RHIResourceState::ShaderResource);
    graph.SetExportState(second, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    FakeCommandContext context;
    RenderGraphValidationAccess::Execute(graph, context);

    EXPECT_EQ(pool.GetStats().recordingTextureLeases, 0u);
    EXPECT_EQ(pool.GetStats().texturesInUse, 0u);
    EXPECT_EQ(graph.GetCompileStats().partialRealizationRollbackCount, 1u);
    EXPECT_FALSE(RenderGraphValidationAccess::TakeExecution(graph));
    RenderGraphValidationAccess::Reset(graph);
    pool.EndFrame();
    pool.Shutdown();
}

TEST(RenderGraphValidation, PassRecordingFailureRollsBackEveryRealizedLease)
{
    FakeDevice device;
    TransientResourcePool pool;
    pool.Initialize(&device);
    pool.BeginFrame();

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RenderGraphValidationAccess::SetTransientResourcePool(graph, &pool);
    const RGTextureHandle texture = graph.CreateTexture(
        RHITextureDesc::RenderTarget(
            64, 64, RHIFormat::RGBA8_UNORM));
    RHIBufferDesc bufferDesc;
    bufferDesc.size = 4096;
    bufferDesc.usage = RHIBufferUsage::Structured |
                       RHIBufferUsage::UnorderedAccess;
    const RGBufferHandle buffer = graph.CreateBuffer(bufferDesc);

    struct PassData
    {
        RGTextureHandle texture;
        RGBufferHandle buffer;
    };
    graph.AddPass<PassData>(
        "ThrowDuringRecording",
        RenderGraphPassType::Graphics,
        [texture, buffer](RenderGraphBuilder& builder, PassData& data)
        {
            data.texture = builder.Write(texture);
            data.buffer = builder.Write(buffer);
        },
        [](const PassData&, RHICommandContext&)
        {
            throw std::runtime_error("injected recording failure");
        });
    graph.SetExportState(texture, RHIResourceState::ShaderResource);
    graph.SetExportState(buffer, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    FakeCommandContext context;
    RenderGraphValidationAccess::Execute(graph, context);
    EXPECT_EQ(pool.GetStats().recordingTextureLeases, 0u);
    EXPECT_EQ(pool.GetStats().recordingBufferLeases, 0u);
    EXPECT_EQ(pool.GetStats().leaseAbortCount, 2u);
    EXPECT_EQ(graph.GetCompileStats().partialRealizationRollbackCount, 1u);
    EXPECT_FALSE(RenderGraphValidationAccess::TakeExecution(graph));

    TransientTextureLease reusedTexture = pool.AcquireTextureLease(
        RHITextureDesc::RenderTarget(
            64, 64, RHIFormat::RGBA8_UNORM));
    ASSERT_TRUE(reusedTexture);
    EXPECT_TRUE(reusedTexture.reused);
    EXPECT_TRUE(reusedTexture.AbortUnsubmitted());
    TransientBufferLease reusedBuffer = pool.AcquireBufferLease(bufferDesc);
    ASSERT_TRUE(reusedBuffer);
    EXPECT_TRUE(reusedBuffer.reused);
    EXPECT_TRUE(reusedBuffer.AbortUnsubmitted());

    RenderGraphValidationAccess::Reset(graph);
    pool.EndFrame();
    pool.Shutdown();
}

TEST(RenderGraphValidation, ScopedSameLayoutWriteDependenciesArePreserved)
{
    FakeDevice device;
    device.MutableCapabilities().queueTopology.logicalQueueDomains[
        static_cast<uint8>(RHICommandQueueType::Compute)] = GPUQueueDomain::Compute;

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);

    RHIBufferDesc desc;
    desc.size = 1024;
    desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
    FakeBuffer buffer(desc);

    const RHIAccessSnapshot unorderedAccess = MakeRHIAccessSnapshot(
        RHIResourceState::UnorderedAccess,
        RHIShaderStage::Compute,
        GPUQueueDomain::Graphics,
        RHIContentValidity::Valid);
    RGBufferHandle handle = RenderGraphValidationAccess::ImportBuffer(graph,
        &buffer,
        RHIBufferAccessSnapshot{unorderedAccess, {}});

    struct PassData { RGBufferHandle buffer; };
    graph.AddPass<PassData>(
        "WriteA",
        RenderGraphPassType::Compute,
        [handle, unorderedAccess](RenderGraphBuilder& builder, PassData& data)
        {
            data.buffer = builder.Write(handle, unorderedAccess);
        },
        [](const PassData&, RHICommandContext&) {});
    graph.AddPass<PassData>(
        "WriteB",
        RenderGraphPassType::Compute,
        [handle, unorderedAccess](RenderGraphBuilder& builder, PassData& data)
        {
            data.buffer = builder.Write(handle, unorderedAccess);
        },
        [](const PassData&, RHICommandContext&) {});
    RHIAccessSnapshot generalShaderRead = unorderedAccess;
    generalShaderRead.memoryAccess = RHIMemoryAccess::ShaderRead;
    graph.AddPass<PassData>(
        "ReadGeneral",
        RenderGraphPassType::Compute,
        [handle, generalShaderRead](RenderGraphBuilder& builder, PassData& data)
        {
            data.buffer = builder.Read(handle, generalShaderRead);
        },
        [](const PassData&, RHICommandContext&) {});
    graph.SetExportAccess(handle, generalShaderRead);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    FakeCommandContext ctx;
    RenderGraphValidationAccess::Execute(graph, ctx);
    ASSERT_GE(ctx.bufferBarriers.size(), 2u);
    for (const RHIBufferBarrier& barrier : ctx.bufferBarriers)
    {
        EXPECT_TRUE(barrier.hasScopedAccess);
        EXPECT_EQ(barrier.stateBefore, barrier.stateAfter);
        EXPECT_TRUE(HasDependencyKind(
            barrier.dependencyKind,
            RHIDependencyKind::Memory));
    }
}

TEST(RenderGraphValidation, DiscardIntentKeepsActualBeforeSnapshot)
{
    FakeDevice device;
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);

    RHITextureDesc desc = RHITextureDesc::RenderTarget(
        32, 32, RHIFormat::RGBA8_UNORM);
    RGTextureHandle texture = graph.CreateTexture(desc);
    const RHIAccessSnapshot renderTargetAccess = MakeRHIAccessSnapshot(
        RHIResourceState::RenderTarget,
        RHIShaderStage::None,
        GPUQueueDomain::Graphics,
        RHIContentValidity::Valid);

    struct PassData { RGTextureHandle texture; };
    graph.AddPass<PassData>(
        "DiscardWrite",
        RenderGraphPassType::Graphics,
        [texture, renderTargetAccess](RenderGraphBuilder& builder, PassData& data)
        {
            data.texture = builder.Write(
                texture,
                renderTargetAccess,
                RHIDiscardIntent::Discard);
        },
        [](const PassData&, RHICommandContext&) {});
    graph.SetExportAccess(texture, renderTargetAccess);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    FakeCommandContext ctx;
    RenderGraphValidationAccess::Execute(graph, ctx);
    ASSERT_FALSE(ctx.textureBarriers.empty());
    const RHITextureBarrier& barrier = ctx.textureBarriers.front();
    EXPECT_EQ(barrier.accessBefore.layout, RHIResourceLayout::Undefined);
    EXPECT_EQ(barrier.accessBefore.contentValidity, RHIContentValidity::Invalid);
    EXPECT_EQ(barrier.discardIntent, RHIDiscardIntent::Discard);
    EXPECT_TRUE(HasDependencyKind(
        barrier.dependencyKind,
        RHIDependencyKind::Discard));
}

TEST(RenderGraphValidation, FullExportAggregatesSubresourceContentValidity)
{
    FakeDevice device;
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);

    RHITextureDesc desc = RHITextureDesc::RenderTarget(
        32, 32, RHIFormat::RGBA8_UNORM);
    desc.mipLevels = 2;
    RGTextureHandle texture = graph.CreateTexture(desc);
    const RHIAccessSnapshot renderTargetAccess = MakeRHIAccessSnapshot(
        RHIResourceState::RenderTarget,
        RHIShaderStage::None,
        GPUQueueDomain::Graphics,
        RHIContentValidity::Valid);

    struct PassData { RGTextureHandle texture; };
    for (uint32 mip = 0; mip < desc.mipLevels; ++mip)
    {
        RGTextureHandle mipHandle = texture.Subresource(mip, 0);
        graph.AddPass<PassData>(
            mip == 0 ? "WriteMip0" : "WriteMip1",
            RenderGraphPassType::Graphics,
            [mipHandle, renderTargetAccess](RenderGraphBuilder& builder, PassData& data)
            {
                data.texture = builder.Write(
                    mipHandle,
                    renderTargetAccess,
                    RHIDiscardIntent::Discard);
            },
            [](const PassData&, RHICommandContext&) {});
    }

    graph.SetExportAccess(
        texture,
        MakeRHIAccessSnapshot(RHIResourceState::ShaderResource,
                              RHIShaderStage::Pixel,
                              GPUQueueDomain::Graphics));
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    FakeCommandContext ctx;
    RenderGraphValidationAccess::Execute(graph, ctx);
    EXPECT_EQ(graph.GetRealizedAccess(texture).uniformAccess.contentValidity,
              RHIContentValidity::Valid);
}

TEST(RenderGraphValidation, UnusedAndExportOnlyImportsRespectInitialSubresourceOverrides)
{
    FakeDevice device;
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    auto desc = RHITextureDesc::RenderTarget(32, 32, RHIFormat::RGBA8_UNORM);
    desc.mipLevels = 2;
    auto initial = MakeRHITextureAccessSnapshot(RHIResourceState::ShaderResource, RHIShaderStage::Pixel);
    const auto attachment = MakeRHIAccessSnapshot(
        RHIResourceState::RenderTarget, RHIShaderStage::None,
        GPUQueueDomain::Graphics, RHIContentValidity::Valid);
    initial.subresourceOverrides.push_back({
        RHISubresourceRange{1, 1, 0, 1, RHITextureAspect::Color}, attachment});
    const auto unused = graph.ImportTexture(RHITextureRef(new FakeTexture(desc)), initial);
    RHITextureRef backing(new FakeTexture(desc));
    const auto exported = graph.ImportTexture(backing, initial);
    graph.SetExportAccess(exported, initial.uniformAccess);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    FakeCommandContext commands;
    RenderGraphValidationAccess::Execute(graph, commands);
    EXPECT_EQ(initial, graph.GetRealizedAccess(unused));
    const auto finalAccess = graph.GetRealizedAccess(exported);
    EXPECT_EQ(initial.uniformAccess, finalAccess.uniformAccess);
    EXPECT_TRUE(finalAccess.subresourceOverrides.empty());
    ASSERT_EQ(1u, commands.textureBarriers.size());
    const auto& barrier = commands.textureBarriers.front();
    EXPECT_EQ(backing.Get(), barrier.texture);
    EXPECT_EQ(1u, barrier.subresourceRange.baseMipLevel);
    EXPECT_EQ(1u, barrier.subresourceRange.mipLevelCount);
    EXPECT_EQ(attachment, barrier.accessBefore);
    EXPECT_EQ(initial.uniformAccess, barrier.accessAfter);
}

TEST(RenderGraphValidation, SparseTextureOverridesSurviveRecompileAndMergeOnExport)
{
    FakeDevice device;
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    auto desc = RHITextureDesc::RenderTarget(32, 32, RHIFormat::RGBA8_UNORM);
    desc.mipLevels = 3;
    const auto read = MakeRHIAccessSnapshot(
        RHIResourceState::ShaderResource, RHIShaderStage::Pixel,
        GPUQueueDomain::Graphics, RHIContentValidity::Valid);
    const auto write = MakeRHIAccessSnapshot(
        RHIResourceState::RenderTarget, RHIShaderStage::None,
        GPUQueueDomain::Graphics, RHIContentValidity::Valid);
    auto untouched = write;
    untouched.contentValidity = RHIContentValidity::Invalid;
    RHITextureAccessSnapshot initial;
    initial.uniformAccess = read;
    initial.subresourceOverrides.push_back({
        RHISubresourceRange{2, 1, 0, 1, RHITextureAspect::Color}, untouched});
    struct Data { RGTextureHandle output; };

    for (bool exportAll : {false, true})
    {
        SCOPED_TRACE(exportAll);
        const auto texture = graph.ImportTexture(RHITextureRef(new FakeTexture(desc)), initial);
        ASSERT_TRUE(texture.IsValid());
        graph.AddPass<Data>(
            "WriteFirstMip", RenderGraphPassType::Graphics,
            [texture, write](RenderGraphBuilder& builder, Data& data)
            {
                data.output = builder.Write(texture.Subresource(0), write);
            },
            [](const Data&, RHICommandContext&) {});
        if (exportAll)
            graph.SetExportAccess(texture, read);

        // Compile twice from the original handoff. A stale mip 0 write would
        // replace the required shader-read to attachment transition.
        for (int i = 0; i < 2; ++i)
        {
            RenderGraphValidationAccess::Compile(graph);
            ASSERT_TRUE(graph.GetCompileStats().compileValid);
            EXPECT_EQ(initial, graph.GetRealizedAccess(texture));
        }
        FakeCommandContext commands;
        RenderGraphValidationAccess::Execute(graph, commands);
        ASSERT_FALSE(commands.textureBarriers.empty());
        const auto& first = commands.textureBarriers.front();
        EXPECT_EQ(0u, first.subresourceRange.baseMipLevel);
        EXPECT_EQ(1u, first.subresourceRange.mipLevelCount);
        EXPECT_EQ(read, first.accessBefore);
        EXPECT_EQ(write, first.accessAfter);
        const auto realized = graph.GetRealizedAccess(texture);
        if (!exportAll)
        {
            EXPECT_EQ(read, realized.uniformAccess);
            ASSERT_EQ(2u, realized.subresourceOverrides.size());
            EXPECT_EQ(0u, realized.subresourceOverrides[0].range.baseMipLevel);
            EXPECT_EQ(write, realized.subresourceOverrides[0].access);
            EXPECT_EQ(2u, realized.subresourceOverrides[1].range.baseMipLevel);
            EXPECT_EQ(untouched, realized.subresourceOverrides[1].access);
        }
        else
        {
            EXPECT_TRUE(realized.subresourceOverrides.empty());
            EXPECT_EQ(read.layout, realized.uniformAccess.layout);
            EXPECT_EQ(RHIContentValidity::Unknown, realized.uniformAccess.contentValidity);
            EXPECT_TRUE(std::any_of(commands.textureBarriers.begin(), commands.textureBarriers.end(),
                [&](const RHITextureBarrier& barrier)
                {
                    return barrier.subresourceRange.baseMipLevel == 2 &&
                           barrier.accessBefore == untouched && barrier.accessAfter.layout == read.layout;
                }));
        }
        RenderGraphValidationAccess::Reset(graph);
    }

    // A fresh definition using only whole-texture accesses must stay uniform.
    const auto texture = graph.ImportTexture(RHITextureRef(new FakeTexture(desc)),
        MakeRHITextureAccessSnapshot(RHIResourceState::ShaderResource, RHIShaderStage::Pixel));
    graph.AddPass<Data>(
        "WriteAllMips", RenderGraphPassType::Graphics,
        [texture, write](RenderGraphBuilder& builder, Data& data)
        {
            data.output = builder.Write(texture, write);
        },
        [](const Data&, RHICommandContext&) {});
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    FakeCommandContext commands;
    RenderGraphValidationAccess::Execute(graph, commands);
    ASSERT_EQ(1u, commands.textureBarriers.size());
    EXPECT_EQ(RVX_ALL_MIPS, commands.textureBarriers.front().subresourceRange.mipLevelCount);
    const auto realized = graph.GetRealizedAccess(texture);
    EXPECT_EQ(write, realized.uniformAccess);
    EXPECT_TRUE(realized.subresourceOverrides.empty());
}

TEST(RenderGraphValidation, BufferResourceCreation)
{
    RenderGraph graph;

    RHIBufferDesc bufDesc;
    bufDesc.size = 1024 * 1024;
    bufDesc.usage = RHIBufferUsage::Structured;
    bufDesc.debugName = "TestStructuredBuffer";
    auto buffer = graph.CreateBuffer(bufDesc);

    EXPECT_TRUE(buffer.IsValid());
}

TEST(RenderGraphValidation, MultipleResources)
{
    RenderGraph graph;

    // Create multiple textures
    std::vector<RGTextureHandle> textures;
    for (int i = 0; i < 10; ++i)
    {
        RHITextureDesc desc = RHITextureDesc::RenderTarget(512, 512, RHIFormat::RGBA8_UNORM);
        textures.push_back(graph.CreateTexture(desc));
        EXPECT_TRUE(textures.back().IsValid());
    }

    // Create multiple buffers
    std::vector<RGBufferHandle> buffers;
    for (int i = 0; i < 10; ++i)
    {
        RHIBufferDesc desc;
        desc.size = 4096;
        desc.usage = RHIBufferUsage::Structured;
        buffers.push_back(graph.CreateBuffer(desc));
        EXPECT_TRUE(buffers.back().IsValid());
    }
}

struct SimplePassData
{
    RGTextureHandle colorTarget;
};

TEST(RenderGraphValidation, SinglePass)
{
    RenderGraph graph;

    RHITextureDesc texDesc = RHITextureDesc::RenderTarget(1920, 1080, RHIFormat::RGBA16_FLOAT);
    auto texture = graph.CreateTexture(texDesc);

    graph.AddPass<SimplePassData>(
        "SimplePass",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, SimplePassData& data)
        {
            data.colorTarget = builder.Write(texture, RHIResourceState::RenderTarget);
        },
        [](const SimplePassData&, RHICommandContext&)
        {
            // No-op execution
        });

    graph.SetExportState(texture, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
}

TEST(RenderGraphValidation, DepthTextureArrayLayerWritesFullReadAndExportUseDepthAspect)
{
    FakeDevice device;
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);

    RHITextureDesc shadowDesc = RHITextureDesc::DepthStencil(64, 64, RHIFormat::D32_FLOAT);
    shadowDesc.arraySize = 2;
    shadowDesc.debugName = "DepthArrayForAspectValidation";
    RGTextureHandle shadowArray = graph.CreateTexture(shadowDesc);

    auto makeDepthLayer = [shadowArray](uint32 layer)
    {
        RGTextureHandle handle = shadowArray;
        handle.hasSubresourceRange = true;
        handle.subresourceRange = RHISubresourceRange{0, 1, layer, 1, RHITextureAspect::Depth};
        return handle;
    };

    struct DepthLayerPassData
    {
        RGTextureHandle layer;
    };
    struct DepthReadPassData
    {
        RGTextureHandle shadowArray;
    };

    graph.AddPass<DepthLayerPassData>(
        "WriteDepthLayer0",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, DepthLayerPassData& data)
        {
            data.layer = makeDepthLayer(0);
            builder.SetDepthStencil(data.layer, true, false);
        },
        [](const DepthLayerPassData&, RHICommandContext&)
        {
        });

    graph.AddPass<DepthLayerPassData>(
        "WriteDepthLayer1",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, DepthLayerPassData& data)
        {
            data.layer = makeDepthLayer(1);
            builder.SetDepthStencil(data.layer, true, false);
        },
        [](const DepthLayerPassData&, RHICommandContext&)
        {
        });

    graph.AddPass<DepthReadPassData>(
        "ReadFullDepthArray",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, DepthReadPassData& data)
        {
            data.shadowArray = shadowArray;
            data.shadowArray.hasSubresourceRange = true;
            data.shadowArray.subresourceRange = RHISubresourceRange{0, RVX_ALL_MIPS, 0, RVX_ALL_LAYERS, RHITextureAspect::Depth};
            builder.Read(data.shadowArray, RHIShaderStage::Pixel);
        },
        [](const DepthReadPassData&, RHICommandContext&)
        {
        });

    graph.SetExportState(shadowArray, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_TRUE(stats.compileValid);

    FakeCommandContext ctx;
    RenderGraphValidationAccess::Execute(graph, ctx);

    ASSERT_FALSE(ctx.textureBarriers.empty());
    for (const RHITextureBarrier& barrier : ctx.textureBarriers)
    {
        EXPECT_EQ(barrier.subresourceRange.aspect, RHITextureAspect::Depth);
    }
}

TEST(RenderGraphValidation,
     ReusedDepthArrayResolvesLeaseAccessForEveryFirstUseLayer)
{
    FakeDevice device;
    device.EnableTimelineRetirement();

    RenderSubmissionTracker tracker;
    ASSERT_TRUE(tracker.Initialize(&device));

    TransientResourcePool pool;
    pool.Initialize(&device, &tracker);

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RenderGraphValidationAccess::SetTransientResourcePool(graph, &pool);

    RHITextureDesc shadowDesc =
        RHITextureDesc::DepthStencil(64, 64, RHIFormat::D32_FLOAT);
    shadowDesc.arraySize = 2;
    shadowDesc.debugName = "RenderGraphValidation.ReusedDepthArray";

    const auto recordFrame = [&](FakeCommandContext& context)
    {
        RenderGraphValidationAccess::Reset(graph);
        const RGTextureHandle shadowArray = graph.CreateTexture(shadowDesc);

        const auto makeDepthLayer = [shadowArray](uint32 layer)
        {
            RGTextureHandle handle = shadowArray;
            handle.hasSubresourceRange = true;
            handle.subresourceRange = {
                0, 1, layer, 1, RHITextureAspect::Depth};
            return handle;
        };

        struct DepthLayerPassData
        {
            RGTextureHandle layer;
        };
        struct DepthReadPassData
        {
            RGTextureHandle shadowArray;
        };

        graph.AddPass<DepthLayerPassData>(
            "WriteReusedDepthLayer0",
            RenderGraphPassType::Graphics,
            [&](RenderGraphBuilder& builder, DepthLayerPassData& data)
            {
                data.layer = makeDepthLayer(0);
                builder.SetDepthStencil(data.layer, true, false);
            },
            [](const DepthLayerPassData&, RHICommandContext&) {});
        graph.AddPass<DepthLayerPassData>(
            "WriteReusedDepthLayer1",
            RenderGraphPassType::Graphics,
            [&](RenderGraphBuilder& builder, DepthLayerPassData& data)
            {
                data.layer = makeDepthLayer(1);
                builder.SetDepthStencil(data.layer, true, false);
            },
            [](const DepthLayerPassData&, RHICommandContext&) {});
        graph.AddPass<DepthReadPassData>(
            "ReadReusedDepthArray",
            RenderGraphPassType::Graphics,
            [&](RenderGraphBuilder& builder, DepthReadPassData& data)
            {
                data.shadowArray = shadowArray;
                data.shadowArray.hasSubresourceRange = true;
                data.shadowArray.subresourceRange = {
                    0,
                    RVX_ALL_MIPS,
                    0,
                    RVX_ALL_LAYERS,
                    RHITextureAspect::Depth};
                builder.Read(data.shadowArray, RHIShaderStage::Pixel);
            },
            [](const DepthReadPassData&, RHICommandContext&) {});

        graph.SetExportAccess(
            shadowArray,
            MakeRHIAccessSnapshot(
                RHIResourceState::ShaderResource,
                RHIShaderStage::Pixel,
                GPUQueueDomain::Graphics,
                RHIContentValidity::Valid));
        RenderGraphValidationAccess::Compile(graph);
        EXPECT_TRUE(graph.GetCompileStats().compileValid);
        RenderGraphValidationAccess::Execute(graph, context);
        return RenderGraphValidationAccess::TakeExecution(graph);
    };

    pool.BeginFrame();
    FakeCommandContext firstContext;
    RenderGraphExecution firstExecution = recordFrame(firstContext);
    ASSERT_TRUE(firstExecution);
    GPUCompletionToken firstCompletion;
    ASSERT_TRUE(InsertGPUCompletionPoint(
        firstCompletion, tracker.Submit(&firstContext)));
    ASSERT_TRUE(RenderGraphExecutionTestAccess::MarkAdopted(firstExecution));
    ASSERT_TRUE(RenderGraphExecutionTestAccess::Commit(
        firstExecution, firstCompletion));
    ASSERT_TRUE(firstExecution.Retire());
    pool.EndFrame();

    pool.BeginFrame();
    FakeCommandContext secondContext;
    RenderGraphExecution secondExecution = recordFrame(secondContext);
    ASSERT_TRUE(secondExecution);
    EXPECT_EQ(1u, device.createTextureCount);
    EXPECT_EQ(1u, pool.GetStats().textureHits);

    std::array<bool, 2> sawLayer = {false, false};
    for (const RHITextureBarrier& barrier : secondContext.textureBarriers)
    {
        if (barrier.accessAfter.layout !=
                RHIResourceLayout::DepthStencilWrite ||
            barrier.subresourceRange.mipLevelCount != 1 ||
            barrier.subresourceRange.arrayLayerCount != 1 ||
            barrier.subresourceRange.baseArrayLayer >= sawLayer.size())
        {
            continue;
        }

        const uint32 layer = barrier.subresourceRange.baseArrayLayer;
        sawLayer[layer] = true;
        EXPECT_EQ(RHIResourceLayout::ShaderReadOnly,
                  barrier.accessBefore.layout)
            << "Layer " << layer
            << " did not resolve its first-use state from the pooled lease";
    }
    EXPECT_TRUE(sawLayer[0]);
    EXPECT_TRUE(sawLayer[1]);

    ASSERT_TRUE(secondExecution.AbortUnsubmitted());
    pool.EndFrame();
    RenderGraphValidationAccess::Reset(graph);
    pool.Shutdown();
    tracker.Shutdown();
}

struct MultiPassData
{
    RGTextureHandle texture;
    RGBufferHandle buffer;
};

TEST(RenderGraphValidation, PassChain)
{
    RenderGraph graph;

    // Create resources
    RHITextureDesc texDesc = RHITextureDesc::RenderTarget(1920, 1080, RHIFormat::RGBA16_FLOAT);
    auto gBuffer = graph.CreateTexture(texDesc);
    auto lighting = graph.CreateTexture(texDesc);
    auto final = graph.CreateTexture(texDesc);

    // GBuffer pass
    graph.AddPass<SimplePassData>(
        "GBuffer",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, SimplePassData& data)
        {
            data.colorTarget = builder.Write(gBuffer, RHIResourceState::RenderTarget);
        },
        [](const SimplePassData&, RHICommandContext&) {});

    // Lighting pass - reads GBuffer, writes lighting
    struct LightingPassData
    {
        RGTextureHandle input;
        RGTextureHandle output;
    };

    graph.AddPass<LightingPassData>(
        "Lighting",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, LightingPassData& data)
        {
            data.input = builder.Read(gBuffer);
            data.output = builder.Write(lighting, RHIResourceState::RenderTarget);
        },
        [](const LightingPassData&, RHICommandContext&) {});

    // Final pass - reads lighting, writes final
    graph.AddPass<LightingPassData>(
        "Final",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, LightingPassData& data)
        {
            data.input = builder.Read(lighting);
            data.output = builder.Write(final, RHIResourceState::RenderTarget);
        },
        [](const LightingPassData&, RHICommandContext&) {});

    graph.SetExportState(final, RHIResourceState::Present);
    RenderGraphValidationAccess::Compile(graph);
}

TEST(RenderGraphValidation,
     RayTracingSceneBuildWritesOneTLASStorageBeforeShadowAndReflectionReads)
{
    FakeDevice device;
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);

    RHIBufferDesc storageDesc;
    storageDesc.size = 4096;
    storageDesc.usage = RHIBufferUsage::AccelerationStructureStorage |
        RHIBufferUsage::UnorderedAccess |
        RHIBufferUsage::DeviceAddress;
    storageDesc.debugName = "RayTracingTLASStorage";
    FakeBuffer topLevelASStorage(storageDesc);
    const RGBufferHandle storage = RenderGraphValidationAccess::ImportBuffer(
        graph,
        &topLevelASStorage,
        RHIResourceState::AccelerationStructureRead);
    RHIBufferDesc dispatchOutputDesc;
    dispatchOutputDesc.size = 16;
    dispatchOutputDesc.usage = RHIBufferUsage::Structured |
        RHIBufferUsage::UnorderedAccess;
    dispatchOutputDesc.stride = 16;
    dispatchOutputDesc.debugName = "RayTracingDispatchOutput";
    const RGBufferHandle shadowOutput =
        graph.CreateBuffer(dispatchOutputDesc);
    const RGBufferHandle reflectionOutput =
        graph.CreateBuffer(dispatchOutputDesc);

    struct RayTracingSceneBuildData
    {
        RGBufferHandle storage;
    };
    struct RayTracingDispatchData
    {
        RGBufferHandle storage;
        RGBufferHandle output;
    };

    std::vector<std::string> executedPasses;
    RGBufferHandle buildStorage;
    RGBufferHandle shadowStorage;
    RGBufferHandle reflectionStorage;

    graph.AddPass<RayTracingSceneBuildData>(
        "RayTracingSceneBuild",
        RenderGraphPassType::RayTracing,
        [&executedPasses, storage, &buildStorage](
            RenderGraphBuilder& builder,
            RayTracingSceneBuildData& data)
        {
            data.storage = builder.Write(
                storage,
                RHIResourceState::AccelerationStructureBuildWrite);
            buildStorage = data.storage;
        },
        [&executedPasses](const RayTracingSceneBuildData&,
                           RHICommandContext&)
        {
            executedPasses.push_back("RayTracingSceneBuild");
        });
    graph.AddPass<RayTracingDispatchData>(
        "RayTracedShadowDispatch",
        RenderGraphPassType::RayTracing,
        [&executedPasses, storage, shadowOutput, &shadowStorage](
            RenderGraphBuilder& builder,
            RayTracingDispatchData& data)
        {
            data.storage = builder.Read(
                storage,
                RHIResourceState::AccelerationStructureRead,
                RHIShaderStage::AllRayTracing);
            shadowStorage = data.storage;
            data.output = builder.Write(
                shadowOutput, RHIResourceState::UnorderedAccess);
        },
        [&executedPasses](const RayTracingDispatchData&,
                           RHICommandContext&)
        {
            executedPasses.push_back("RayTracedShadowDispatch");
        });
    graph.AddPass<RayTracingDispatchData>(
        "RayTracedReflectionDispatch",
        RenderGraphPassType::RayTracing,
        [&executedPasses, storage, reflectionOutput, &reflectionStorage](
            RenderGraphBuilder& builder,
            RayTracingDispatchData& data)
        {
            data.storage = builder.Read(
                storage,
                RHIResourceState::AccelerationStructureRead,
                RHIShaderStage::AllRayTracing);
            reflectionStorage = data.storage;
            data.output = builder.Write(
                reflectionOutput, RHIResourceState::UnorderedAccess);
        },
        [&executedPasses](const RayTracingDispatchData&,
                           RHICommandContext&)
        {
            executedPasses.push_back("RayTracedReflectionDispatch");
        });
    graph.SetExportState(storage, RHIResourceState::AccelerationStructureRead);
    graph.SetExportState(shadowOutput, RHIResourceState::Common);
    graph.SetExportState(reflectionOutput, RHIResourceState::Common);

    EXPECT_TRUE(buildStorage.IsValid());
    EXPECT_TRUE(shadowStorage.IsValid());
    EXPECT_TRUE(reflectionStorage.IsValid());
    EXPECT_EQ(buildStorage.index, storage.index);
    EXPECT_EQ(shadowStorage.index, storage.index);
    EXPECT_EQ(reflectionStorage.index, storage.index);
    EXPECT_EQ(buildStorage.graphIdentity, storage.graphIdentity);
    EXPECT_EQ(shadowStorage.recordingGeneration, storage.recordingGeneration);
    EXPECT_EQ(reflectionStorage.recordingGeneration,
              storage.recordingGeneration);

    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    const RenderGraph::Diagnostics diagnostics = graph.GetDiagnostics();
    const auto findPass = [&diagnostics](std::string_view name)
        -> const RenderGraph::PassDiagnostic*
    {
        const auto it = std::find_if(
            diagnostics.passes.begin(),
            diagnostics.passes.end(),
            [name](const RenderGraph::PassDiagnostic& pass)
            {
                return pass.name == name;
            });
        return it != diagnostics.passes.end() ? &*it : nullptr;
    };
    const RenderGraph::PassDiagnostic* const buildPass =
        findPass("RayTracingSceneBuild");
    const RenderGraph::PassDiagnostic* const shadowPass =
        findPass("RayTracedShadowDispatch");
    const RenderGraph::PassDiagnostic* const reflectionPass =
        findPass("RayTracedReflectionDispatch");
    ASSERT_NE(buildPass, nullptr);
    ASSERT_NE(shadowPass, nullptr);
    ASSERT_NE(reflectionPass, nullptr);
    EXPECT_EQ(buildPass->type, RenderGraphPassType::RayTracing);
    EXPECT_EQ(shadowPass->type, RenderGraphPassType::RayTracing);
    EXPECT_EQ(reflectionPass->type, RenderGraphPassType::RayTracing);
    ASSERT_EQ(buildPass->usages.size(), 1u);
    ASSERT_EQ(shadowPass->usages.size(), 2u);
    ASSERT_EQ(reflectionPass->usages.size(), 2u);
    EXPECT_EQ(buildPass->usages[0].type,
              RenderGraph::DiagnosticResourceType::Buffer);
    EXPECT_EQ(buildPass->usages[0].access,
              RenderGraph::DiagnosticAccessType::Write);
    EXPECT_EQ(buildPass->usages[0].resourceIndex, storage.index);
    EXPECT_EQ(buildPass->usages[0].desiredState,
              RHIResourceState::AccelerationStructureBuildWrite);
    for (const RenderGraph::PassDiagnostic* pass :
         {shadowPass, reflectionPass})
    {
        const auto storageUsage = std::find_if(
            pass->usages.begin(), pass->usages.end(),
            [storage](const RenderGraph::ResourceUsageDiagnostic& usage)
            {
                return usage.resourceIndex == storage.index;
            });
        ASSERT_NE(storageUsage, pass->usages.end());
        EXPECT_EQ(storageUsage->type,
                  RenderGraph::DiagnosticResourceType::Buffer);
        EXPECT_EQ(storageUsage->access,
                  RenderGraph::DiagnosticAccessType::Read);
        EXPECT_EQ(storageUsage->resourceIndex, storage.index);
        EXPECT_EQ(storageUsage->desiredState,
                  RHIResourceState::AccelerationStructureRead);
        EXPECT_EQ(storageUsage->stages, RHIShaderStage::AllRayTracing);
        EXPECT_NE(std::find(pass->dependencies.begin(),
                            pass->dependencies.end(),
                            buildPass->index),
                  pass->dependencies.end());
    }

    const auto findExecutionPosition = [&diagnostics](uint32 passIndex)
    {
        return std::find(diagnostics.executionOrder.begin(),
                         diagnostics.executionOrder.end(),
                         passIndex);
    };
    const auto buildPosition = findExecutionPosition(buildPass->index);
    const auto shadowPosition = findExecutionPosition(shadowPass->index);
    const auto reflectionPosition =
        findExecutionPosition(reflectionPass->index);
    ASSERT_NE(buildPosition, diagnostics.executionOrder.end());
    ASSERT_NE(shadowPosition, diagnostics.executionOrder.end());
    ASSERT_NE(reflectionPosition, diagnostics.executionOrder.end());
    EXPECT_LT(buildPosition, shadowPosition);
    EXPECT_LT(buildPosition, reflectionPosition);

    FakeCommandContext context;
    RenderGraphValidationAccess::Execute(graph, context);
    ASSERT_EQ(executedPasses.size(), 3u);
    EXPECT_EQ(executedPasses[0], "RayTracingSceneBuild");
    EXPECT_EQ(executedPasses[1], "RayTracedShadowDispatch");
    EXPECT_EQ(executedPasses[2], "RayTracedReflectionDispatch");

    const auto buildToTraceBarrier = std::find_if(
        context.bufferBarriers.begin(),
        context.bufferBarriers.end(),
        [&topLevelASStorage](const RHIBufferBarrier& barrier)
        {
            return barrier.buffer == &topLevelASStorage &&
                barrier.stateBefore ==
                    RHIResourceState::AccelerationStructureBuildWrite &&
                barrier.stateAfter ==
                    RHIResourceState::AccelerationStructureRead;
        });
    ASSERT_NE(buildToTraceBarrier, context.bufferBarriers.end());
    EXPECT_TRUE(buildToTraceBarrier->hasScopedAccess);
    EXPECT_TRUE(HasDependencyKind(buildToTraceBarrier->dependencyKind,
                                  RHIDependencyKind::Transition));
    EXPECT_TRUE(HasDependencyKind(buildToTraceBarrier->dependencyKind,
                                  RHIDependencyKind::Memory));
    EXPECT_TRUE(HasAnyAccess(
        buildToTraceBarrier->accessBefore.memoryAccess,
        RHIMemoryAccess::AccelerationStructureWrite));
    EXPECT_TRUE(HasAnyAccess(
        buildToTraceBarrier->accessAfter.memoryAccess,
        RHIMemoryAccess::AccelerationStructureRead));
}

TEST(RenderGraphValidation, DiagnosticsSnapshotReportsPassResourcesLifetimesAndMemory)
{
    RenderGraph graph;

    RHITextureDesc colorDesc = RHITextureDesc::RenderTarget(64, 64, RHIFormat::RGBA8_UNORM);
    colorDesc.debugName = "DiagnosticColor";
    RGTextureHandle color = graph.CreateTexture(colorDesc);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
    bufferDesc.debugName = "DiagnosticBuffer";
    RGBufferHandle buffer = graph.CreateBuffer(bufferDesc);

    struct ProduceColorData
    {
        RGTextureHandle output;
    };

    graph.AddPass<ProduceColorData>(
        "ProduceColor",
        RenderGraphPassType::Graphics,
        [color](RenderGraphBuilder& builder, ProduceColorData& data)
        {
            data.output = builder.Write(color, RHIResourceState::RenderTarget);
        },
        [](const ProduceColorData&, RHICommandContext&)
        {
        });

    struct ConsumeColorData
    {
        RGTextureHandle input;
        RGBufferHandle output;
    };

    graph.AddPass<ConsumeColorData>(
        "ConsumeColor",
        RenderGraphPassType::Compute,
        [color, buffer](RenderGraphBuilder& builder, ConsumeColorData& data)
        {
            data.input = builder.Read(color, RHIResourceState::ShaderResource, RHIShaderStage::Compute);
            data.output = builder.Write(buffer, RHIResourceState::UnorderedAccess);
        },
        [](const ConsumeColorData&, RHICommandContext&)
        {
        });

    graph.SetExportState(buffer, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    auto diagnostics = graph.GetDiagnostics();
    EXPECT_STREQ(diagnostics.schemaId, RVX_RENDER_GRAPH_DIAGNOSTICS_SCHEMA_ID);
    EXPECT_EQ(diagnostics.schemaVersion, RVX_RENDER_GRAPH_DIAGNOSTICS_SCHEMA_VERSION);
    ASSERT_TRUE(diagnostics.compileStats.compileValid);
    ASSERT_EQ(diagnostics.passes.size(), 2u);
    ASSERT_EQ(diagnostics.resources.size(), 2u);
    ASSERT_EQ(diagnostics.executionOrder.size(), 2u);

    EXPECT_EQ(diagnostics.passes[0].name, "ProduceColor");
    EXPECT_EQ(diagnostics.passes[0].type, RenderGraphPassType::Graphics);
    EXPECT_FALSE(diagnostics.passes[0].culled);
    ASSERT_EQ(diagnostics.passes[0].usages.size(), 1u);
    EXPECT_EQ(diagnostics.passes[0].usages[0].access, RenderGraph::DiagnosticAccessType::Write);
    EXPECT_EQ(diagnostics.passes[0].usages[0].type, RenderGraph::DiagnosticResourceType::Texture);

    EXPECT_EQ(diagnostics.passes[1].name, "ConsumeColor");
    EXPECT_EQ(diagnostics.passes[1].type, RenderGraphPassType::Compute);
    ASSERT_EQ(diagnostics.passes[1].usages.size(), 2u);
    EXPECT_EQ(diagnostics.passes[1].usages[0].access, RenderGraph::DiagnosticAccessType::Read);
    EXPECT_EQ(diagnostics.passes[1].usages[0].stages, RHIShaderStage::Compute);
    EXPECT_EQ(diagnostics.passes[1].usages[1].access, RenderGraph::DiagnosticAccessType::Write);

    auto textureIt = std::find_if(
        diagnostics.resources.begin(),
        diagnostics.resources.end(),
        [](const RenderGraph::ResourceDiagnostic& resource)
        {
            return resource.type == RenderGraph::DiagnosticResourceType::Texture;
        });
    ASSERT_NE(textureIt, diagnostics.resources.end());
    EXPECT_EQ(textureIt->name, "DiagnosticColor");
    EXPECT_TRUE(textureIt->used);
    EXPECT_EQ(textureIt->firstUsePass, 0u);
    EXPECT_EQ(textureIt->lastUsePass, 1u);
    EXPECT_EQ(textureIt->width, 64u);
    EXPECT_EQ(textureIt->height, 64u);
    EXPECT_GE(textureIt->estimatedMemoryBytes, 64u * 64u * 4u);

    auto bufferIt = std::find_if(
        diagnostics.resources.begin(),
        diagnostics.resources.end(),
        [](const RenderGraph::ResourceDiagnostic& resource)
        {
            return resource.type == RenderGraph::DiagnosticResourceType::Buffer;
        });
    ASSERT_NE(bufferIt, diagnostics.resources.end());
    EXPECT_EQ(bufferIt->name, "DiagnosticBuffer");
    EXPECT_TRUE(bufferIt->used);
    EXPECT_TRUE(bufferIt->hasExportState);
    EXPECT_EQ(bufferIt->exportState, RHIResourceState::ShaderResource);
    EXPECT_EQ(bufferIt->bufferSize, 1024u);
    EXPECT_GE(bufferIt->estimatedMemoryBytes, 1024u);

    EXPECT_GE(diagnostics.estimatedTransientMemoryBytes,
              textureIt->estimatedMemoryBytes + bufferIt->estimatedMemoryBytes);
    EXPECT_EQ(diagnostics.estimatedUsedTransientMemoryBytes,
              diagnostics.estimatedTransientMemoryBytes);

    std::string dump = graph.ExportDiagnosticsText();
    EXPECT_NE(dump.find("RenderGraph Diagnostics"), std::string::npos);
    EXPECT_NE(dump.find(
                  "Schema: " + std::to_string(
                      RVX_RENDER_GRAPH_DIAGNOSTICS_SCHEMA_VERSION)),
              std::string::npos);
    EXPECT_NE(dump.find(RVX_RENDER_GRAPH_DIAGNOSTICS_SCHEMA_ID), std::string::npos);
    EXPECT_NE(dump.find("ProduceColor"), std::string::npos);
    EXPECT_NE(dump.find("DiagnosticColor"), std::string::npos);
    EXPECT_NE(dump.find("Estimated transient memory"), std::string::npos);
    EXPECT_NE(dump.find("Buffer range barriers: supported"),
              std::string::npos);

    std::string json = graph.ExportDiagnosticsJson();
    EXPECT_NE(json.find(
                  "\"schemaVersion\": " + std::to_string(
                      RVX_RENDER_GRAPH_DIAGNOSTICS_SCHEMA_VERSION)),
              std::string::npos);
    EXPECT_NE(json.find("\"schemaId\": \"RVX.RenderGraph.Diagnostics\""), std::string::npos);
    EXPECT_NE(json.find("\"id\": \"renderGraphDiagnosticsJson\""), std::string::npos);
    EXPECT_NE(json.find("\"kind\": \"RenderGraphDiagnosticsJson\""), std::string::npos);
    EXPECT_NE(json.find("\"contentType\": \"application/json\""), std::string::npos);
    EXPECT_NE(json.find("\"contentHash\": \"\""), std::string::npos);
    EXPECT_NE(json.find("\"relativePath\": \"\""), std::string::npos);
    EXPECT_NE(json.find("\"compile\": {"), std::string::npos);
    EXPECT_NE(json.find("\"bufferRangeBarriersSupported\": true"),
              std::string::npos);
    EXPECT_NE(json.find("\"bufferRangeBarrierCollapseCount\": 0"),
              std::string::npos);
    EXPECT_NE(json.find("\"execution\": {"), std::string::npos);
    EXPECT_NE(json.find("\"memory\": {"), std::string::npos);
    EXPECT_NE(json.find("\"schedule\": {"), std::string::npos);
    EXPECT_NE(json.find("\"executionOrder\": [0, 1]"), std::string::npos);
    EXPECT_NE(json.find("\"passes\": ["), std::string::npos);
    EXPECT_NE(json.find("\"name\": \"ProduceColor\""), std::string::npos);
    EXPECT_NE(json.find("\"type\": \"Compute\""), std::string::npos);
    EXPECT_NE(json.find("\"usages\": ["), std::string::npos);
    EXPECT_NE(json.find("\"resources\": ["), std::string::npos);
    EXPECT_NE(json.find("\"name\": \"DiagnosticColor\""), std::string::npos);
    EXPECT_NE(json.find("\"plannedQueueBatches\": ["), std::string::npos);
    EXPECT_NE(json.find("\"queueSyncs\": ["), std::string::npos);
    EXPECT_FALSE(graph.SaveDiagnosticsJson(nullptr));
    EXPECT_FALSE(graph.SaveDiagnosticsJson(""));

    const std::string suffix =
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::filesystem::path jsonPath =
        std::filesystem::temp_directory_path() / ("RVX_RenderGraphDiagnostics_" + suffix + ".json");
    const std::string jsonPathString = jsonPath.string();
    ASSERT_TRUE(graph.SaveDiagnosticsJson(jsonPathString.c_str()));
    EXPECT_EQ(ReadTextFile(jsonPath), json);
    std::error_code removeError;
    std::filesystem::remove(jsonPath, removeError);

    RenderGraphValidationAccess::Reset(graph);
    diagnostics = graph.GetDiagnostics();
    EXPECT_STREQ(diagnostics.schemaId, RVX_RENDER_GRAPH_DIAGNOSTICS_SCHEMA_ID);
    EXPECT_EQ(diagnostics.schemaVersion, RVX_RENDER_GRAPH_DIAGNOSTICS_SCHEMA_VERSION);
    EXPECT_TRUE(diagnostics.passes.empty());
    EXPECT_TRUE(diagnostics.resources.empty());
    EXPECT_TRUE(diagnostics.executionOrder.empty());
    EXPECT_EQ(diagnostics.estimatedTransientMemoryBytes, 0u);
}

TEST(RenderGraphValidation, PassCulling)
{
    RenderGraph graph;

    RHITextureDesc texDesc = RHITextureDesc::RenderTarget(256, 256, RHIFormat::RGBA8_UNORM);
    auto usedTexture = graph.CreateTexture(texDesc);
    auto unusedTexture = graph.CreateTexture(texDesc);

    // This pass writes to usedTexture - should NOT be culled
    graph.AddPass<SimplePassData>(
        "UsedPass",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, SimplePassData& data)
        {
            data.colorTarget = builder.Write(usedTexture, RHIResourceState::RenderTarget);
        },
        [](const SimplePassData&, RHICommandContext&) {});

    // This pass writes to unusedTexture - SHOULD be culled
    graph.AddPass<SimplePassData>(
        "UnusedPass",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, SimplePassData& data)
        {
            data.colorTarget = builder.Write(unusedTexture, RHIResourceState::RenderTarget);
        },
        [](const SimplePassData&, RHICommandContext&) {});

    // Only export usedTexture
    graph.SetExportState(usedTexture, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    // Check that unused pass was culled
    const auto& stats = graph.GetCompileStats();
    EXPECT_TRUE(stats.culledPasses > 0);
}

TEST(RenderGraphValidation, MemoryAliasing)
{
    RenderGraph graph;
    RenderGraphValidationAccess::SetMemoryAliasingEnabled(graph, true);

    RHITextureDesc texDesc = RHITextureDesc::RenderTarget(1024, 1024, RHIFormat::RGBA16_FLOAT);

    // Create textures with non-overlapping lifetimes
    auto texA = graph.CreateTexture(texDesc);
    auto texB = graph.CreateTexture(texDesc);
    auto texC = graph.CreateTexture(texDesc);
    auto final = graph.CreateTexture(texDesc);

    // Pass 1: Write A
    graph.AddPass<SimplePassData>(
        "PassA",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, SimplePassData& data)
        {
            data.colorTarget = builder.Write(texA, RHIResourceState::RenderTarget);
        },
        [](const SimplePassData&, RHICommandContext&) {});

    // Pass 2: Read A, Write B (A's lifetime ends)
    struct TwoTexturePass
    {
        RGTextureHandle input;
        RGTextureHandle output;
    };

    graph.AddPass<TwoTexturePass>(
        "PassB",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, TwoTexturePass& data)
        {
            data.input = builder.Read(texA);
            data.output = builder.Write(texB, RHIResourceState::RenderTarget);
        },
        [](const TwoTexturePass&, RHICommandContext&) {});

    // Pass 3: Read B, Write C (B's lifetime ends)
    graph.AddPass<TwoTexturePass>(
        "PassC",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, TwoTexturePass& data)
        {
            data.input = builder.Read(texB);
            data.output = builder.Write(texC, RHIResourceState::RenderTarget);
        },
        [](const TwoTexturePass&, RHICommandContext&) {});

    // Pass 4: Read C, Write final
    graph.AddPass<TwoTexturePass>(
        "FinalPass",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, TwoTexturePass& data)
        {
            data.input = builder.Read(texC);
            data.output = builder.Write(final, RHIResourceState::RenderTarget);
        },
        [](const TwoTexturePass&, RHICommandContext&) {});

    graph.SetExportState(final, RHIResourceState::Present);
    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();

    EXPECT_FALSE(graph.IsMemoryAliasingEnabled());
    EXPECT_FALSE(stats.memoryAliasingEnabled);
    EXPECT_TRUE(stats.memoryAliasingUnsupportedRequested);
    EXPECT_FALSE(stats.explicitAliasingBarriersSupported);
    EXPECT_EQ(stats.aliasedTextureCount, 0u);
    EXPECT_EQ(stats.aliasedBufferCount, 0u);
}

TEST(RenderGraphValidation, ExplicitAliasingReusesMemoryAndEmitsOwnershipBarrier)
{
    FakeDevice device;
    device.MutableCapabilities().supportsExplicitResourceBarriers = true;
    device.MutableCapabilities().supportsExplicitAliasingBarriers = true;

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RenderGraphValidationAccess::SetMemoryAliasingEnabled(graph, true);

    const RHITextureDesc textureDesc =
        RHITextureDesc::RenderTarget(128, 128, RHIFormat::RGBA16_FLOAT);
    const RGTextureHandle first = graph.CreateTexture(textureDesc);
    const RGTextureHandle bridge = graph.CreateTexture(textureDesc);
    const RGTextureHandle reused = graph.CreateTexture(textureDesc);

    struct TwoTexturePass
    {
        RGTextureHandle input;
        RGTextureHandle output;
    };

    graph.AddPass<SimplePassData>(
        "ProduceFirst",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, SimplePassData& data)
        {
            data.colorTarget = builder.Write(
                first,
                RHIResourceState::RenderTarget);
        },
        [](const SimplePassData&, RHICommandContext&) {});
    graph.AddPass<TwoTexturePass>(
        "BridgeLifetime",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, TwoTexturePass& data)
        {
            data.input = builder.Read(first);
            data.output = builder.Write(
                bridge,
                RHIResourceState::RenderTarget);
        },
        [](const TwoTexturePass&, RHICommandContext&) {});
    graph.AddPass<TwoTexturePass>(
        "ReuseFirstAllocation",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, TwoTexturePass& data)
        {
            data.input = builder.Read(bridge);
            data.output = builder.Write(
                reused,
                RHIResourceState::RenderTarget);
        },
        [](const TwoTexturePass&, RHICommandContext&) {});

    graph.SetExportState(reused, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    const RenderGraph::CompileStats& stats = graph.GetCompileStats();
    EXPECT_TRUE(graph.IsMemoryAliasingEnabled());
    EXPECT_TRUE(stats.memoryAliasingEnabled);
    EXPECT_FALSE(stats.memoryAliasingUnsupportedRequested);
    EXPECT_TRUE(stats.explicitAliasingBarriersSupported);
    EXPECT_EQ(stats.aliasedTextureCount, 2u);
    EXPECT_EQ(stats.aliasedBufferCount, 0u);
    // Compilation is allocation-free even when aliasing is enabled. Physical
    // heaps and placed resources are realized only by execution.
    EXPECT_EQ(device.createPlacedTextureCount, 0u);
    EXPECT_LT(stats.memoryWithAliasing, stats.memoryWithoutAliasing);

    FakeCommandContext context;
    RenderGraphValidationAccess::Execute(graph, context);

    EXPECT_EQ(device.createPlacedTextureCount, 3u);

    ASSERT_EQ(context.aliasingBarriers.size(), 1u);
    EXPECT_NE(context.aliasingBarriers[0].resourceBefore, nullptr);
    EXPECT_NE(context.aliasingBarriers[0].resourceAfter, nullptr);
    EXPECT_NE(context.aliasingBarriers[0].resourceBefore,
              context.aliasingBarriers[0].resourceAfter);
}

TEST(RenderGraphValidation,
     ImportedResourcesReportMetadataLifetimesMemoryAndNoAliasing)
{
    FakeDevice device;
    device.MutableCapabilities().supportsExplicitResourceBarriers = true;
    device.MutableCapabilities().supportsExplicitAliasingBarriers = true;

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RenderGraphValidationAccess::SetMemoryAliasingEnabled(graph, true);

    const RHITextureDesc historyDesc = RHITextureDesc::RenderTarget(
        64, 64, RHIFormat::RGBA16_FLOAT);
    const RGTextureHandle history = graph.ImportTexture(
        RHITextureRef(new FakeTexture(historyDesc)),
        RHIResourceState::ShaderResource,
        {"HistoryInput", RGImportedResourceClass::History});
    const RGTextureHandle unusedExternal = graph.ImportTexture(
        RHITextureRef(new FakeTexture(historyDesc)),
        RHIResourceState::ShaderResource,
        {"UnusedExternal", RGImportedResourceClass::External});

    RHIBufferDesc persistentDesc;
    persistentDesc.size = 1024;
    persistentDesc.usage = RHIBufferUsage::Structured |
        RHIBufferUsage::UnorderedAccess;
    const RGBufferHandle persistent = graph.ImportBuffer(
        RHIBufferRef(new FakeBuffer(persistentDesc)),
        RHIResourceState::Common,
        {"PersistentOutput", RGImportedResourceClass::Persistent});
    const RGTextureHandle transient = graph.CreateTexture(historyDesc);

    struct ProduceData
    {
        RGTextureHandle input;
        RGTextureHandle output;
    };
    graph.AddPass<ProduceData>(
        "UseHistory",
        RenderGraphPassType::Graphics,
        [history, transient](RenderGraphBuilder& builder, ProduceData& data)
        {
            data.input = builder.Read(history);
            data.output = builder.Write(transient);
        },
        [](const ProduceData&, RHICommandContext&) {});

    struct ConsumeData
    {
        RGTextureHandle input;
        RGBufferHandle output;
    };
    graph.AddPass<ConsumeData>(
        "PublishPersistent",
        RenderGraphPassType::Compute,
        [transient, persistent](RenderGraphBuilder& builder, ConsumeData& data)
        {
            data.input = builder.Read(transient, RHIShaderStage::Compute);
            data.output = builder.Write(
                persistent,
                RHIResourceState::UnorderedAccess);
        },
        [](const ConsumeData&, RHICommandContext&) {});
    graph.SetExportState(persistent, RHIResourceState::ShaderResource);

    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    ASSERT_TRUE(graph.IsMemoryAliasingEnabled());

    const RenderGraph::Diagnostics diagnostics = graph.GetDiagnostics();
    const auto findResource = [&diagnostics](std::string_view name)
        -> const RenderGraph::ResourceDiagnostic*
    {
        const auto it = std::find_if(
            diagnostics.resources.begin(),
            diagnostics.resources.end(),
            [name](const RenderGraph::ResourceDiagnostic& resource)
            {
                return resource.name == name;
            });
        return it == diagnostics.resources.end() ? nullptr : &*it;
    };

    const auto* historyDiagnostic = findResource("HistoryInput");
    ASSERT_NE(historyDiagnostic, nullptr);
    EXPECT_TRUE(historyDiagnostic->imported);
    EXPECT_EQ(historyDiagnostic->importedResourceClass,
              RGImportedResourceClass::History);
    EXPECT_TRUE(historyDiagnostic->used);
    EXPECT_EQ(historyDiagnostic->firstUsePass, 0u);
    EXPECT_EQ(historyDiagnostic->lastUsePass, 0u);
    EXPECT_GT(historyDiagnostic->estimatedMemoryBytes, 0u);
    EXPECT_FALSE(historyDiagnostic->aliased);
    EXPECT_EQ(historyDiagnostic->aliasHeapIndex, RVX_INVALID_INDEX);

    const auto* unusedDiagnostic = findResource("UnusedExternal");
    ASSERT_NE(unusedDiagnostic, nullptr);
    EXPECT_TRUE(unusedDiagnostic->imported);
    EXPECT_EQ(unusedDiagnostic->importedResourceClass,
              RGImportedResourceClass::External);
    EXPECT_FALSE(unusedDiagnostic->used);
    EXPECT_EQ(unusedDiagnostic->firstUsePass, RVX_INVALID_INDEX);
    EXPECT_EQ(unusedDiagnostic->lastUsePass, RVX_INVALID_INDEX);
    EXPECT_GT(unusedDiagnostic->estimatedMemoryBytes, 0u);
    EXPECT_FALSE(unusedDiagnostic->aliased);

    const auto* persistentDiagnostic = findResource("PersistentOutput");
    ASSERT_NE(persistentDiagnostic, nullptr);
    EXPECT_TRUE(persistentDiagnostic->imported);
    EXPECT_EQ(persistentDiagnostic->importedResourceClass,
              RGImportedResourceClass::Persistent);
    EXPECT_TRUE(persistentDiagnostic->used);
    EXPECT_EQ(persistentDiagnostic->firstUsePass, 1u);
    EXPECT_EQ(persistentDiagnostic->lastUsePass, 1u);
    EXPECT_GT(persistentDiagnostic->estimatedMemoryBytes, 0u);
    EXPECT_FALSE(persistentDiagnostic->aliased);

    const auto* transientDiagnostic = findResource("Texture2");
    ASSERT_NE(transientDiagnostic, nullptr);
    EXPECT_FALSE(transientDiagnostic->imported);
    EXPECT_TRUE(transientDiagnostic->used);
    EXPECT_EQ(transientDiagnostic->firstUsePass, 0u);
    EXPECT_EQ(transientDiagnostic->lastUsePass, 1u);
    EXPECT_GT(transientDiagnostic->estimatedMemoryBytes, 0u);

    EXPECT_EQ(
        diagnostics.estimatedImportedMemoryBytes,
        historyDiagnostic->estimatedMemoryBytes +
            unusedDiagnostic->estimatedMemoryBytes +
            persistentDiagnostic->estimatedMemoryBytes);
    EXPECT_EQ(
        diagnostics.estimatedUsedImportedMemoryBytes,
        historyDiagnostic->estimatedMemoryBytes +
            persistentDiagnostic->estimatedMemoryBytes);

    const std::string json = graph.ExportDiagnosticsJson();
    EXPECT_NE(json.find("\"importedResourceClass\": \"History\""),
              std::string::npos);
    EXPECT_NE(json.find("\"importedResourceClass\": \"Persistent\""),
              std::string::npos);
    EXPECT_NE(json.find("\"estimatedUsedImportedMemoryBytes\":"),
              std::string::npos);
}

TEST(RenderGraphValidation,
     ImportedResourceDiagnosticNamesDoNotChangeClassifiedPlanHash)
{
    const auto compilePlanHash = [](std::string diagnosticName,
                                    RGImportedResourceClass resourceClass)
    {
        RenderGraph graph;
        const RHITextureDesc desc = RHITextureDesc::RenderTarget(
            32, 32, RHIFormat::RGBA8_UNORM);
        const RGTextureHandle imported = graph.ImportTexture(
            RHITextureRef(new FakeTexture(desc)),
            RHIResourceState::ShaderResource,
            {std::move(diagnosticName), resourceClass});
        graph.SetExportState(imported, RHIResourceState::ShaderResource);
        RenderGraphValidationAccess::Compile(graph);
        EXPECT_TRUE(graph.GetCompileStats().compileValid);
        return graph.GetCompileStats().planHash;
    };

    const uint64 firstExternal = compilePlanHash(
        "RHI_Debug_Name_A", RGImportedResourceClass::External);
    const uint64 secondExternal = compilePlanHash(
        "RHI_Debug_Name_B", RGImportedResourceClass::External);
    const uint64 history = compilePlanHash(
        "RHI_Debug_Name_A", RGImportedResourceClass::History);

    EXPECT_NE(firstExternal, 0u);
    EXPECT_EQ(firstExternal, secondExternal);
    EXPECT_NE(firstExternal, history);
}

TEST(RenderGraphValidation,
     ImportedResourceClassRejectsInvalidTextureAndBufferMetadata)
{
    RenderGraph graph;
    const auto invalidClass = static_cast<RGImportedResourceClass>(255u);

    const RHITextureDesc textureDesc = RHITextureDesc::RenderTarget(
        32, 32, RHIFormat::RGBA8_UNORM);
    const RGTextureHandle texture = graph.ImportTexture(
        RHITextureRef(new FakeTexture(textureDesc)),
        RHIResourceState::ShaderResource,
        {"InvalidTextureClass", invalidClass});
    EXPECT_FALSE(texture.IsValid());

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 256;
    bufferDesc.usage = RHIBufferUsage::Structured;
    const RGBufferHandle buffer = graph.ImportBuffer(
        RHIBufferRef(new FakeBuffer(bufferDesc)),
        RHIResourceState::ShaderResource,
        {"InvalidBufferClass", invalidClass});
    EXPECT_FALSE(buffer.IsValid());

    const RenderGraph::Diagnostics diagnostics = graph.GetDiagnostics();
    EXPECT_TRUE(diagnostics.resources.empty());
}

TEST(RenderGraphValidation,
     ExtremeEstimatedMemorySaturatesWithoutWrappingImportedOrTransientTotals)
{
    constexpr uint64 maximum = std::numeric_limits<uint64>::max();
    RHITextureDesc extremeTextureDesc = RHITextureDesc::RenderTarget(
        std::numeric_limits<uint32>::max(),
        std::numeric_limits<uint32>::max(),
        RHIFormat::RGBA32_FLOAT);
    // One mip, layer, and depth slice keep graph subresource tracking bounded;
    // width * height * bytes-per-pixel * sample-count still overflows a raw
    // uint64 estimate and exercises the checked multiplication path.
    extremeTextureDesc.depth = 1;
    extremeTextureDesc.arraySize = 1;
    extremeTextureDesc.sampleCount = RHISampleCount::Count16;

    RHIBufferDesc extremeBufferDesc;
    extremeBufferDesc.size = maximum;
    extremeBufferDesc.usage = RHIBufferUsage::Structured |
        RHIBufferUsage::UnorderedAccess;

    struct ExtremePassData
    {
        RGTextureHandle texture{};
        RGBufferHandle buffer{};
    };

    const auto addExtremeWrites = [](RenderGraph& graph,
                                     RGTextureHandle texture,
                                     RGBufferHandle buffer)
    {
        graph.AddPass<ExtremePassData>(
            "ExtremeEstimateUse",
            RenderGraphPassType::Graphics,
            [texture, buffer](RenderGraphBuilder& builder,
                              ExtremePassData& data)
            {
                data.texture = builder.Write(
                    texture, RHIResourceState::RenderTarget);
                data.buffer = builder.Write(
                    buffer, RHIResourceState::UnorderedAccess);
            },
            [](const ExtremePassData&, RHICommandContext&) {});
        graph.SetExportState(texture, RHIResourceState::ShaderResource);
        graph.SetExportState(buffer, RHIResourceState::ShaderResource);
    };

    RenderGraph importedGraph;
    const RGTextureHandle importedTexture = importedGraph.ImportTexture(
        RHITextureRef(new FakeTexture(extremeTextureDesc)),
        RHIResourceState::ShaderResource,
        {"ExtremeImportedTexture", RGImportedResourceClass::History});
    const RGBufferHandle importedBuffer = importedGraph.ImportBuffer(
        RHIBufferRef(new FakeBuffer(extremeBufferDesc)),
        RHIResourceState::ShaderResource,
        {"ExtremeImportedBuffer", RGImportedResourceClass::Persistent});
    addExtremeWrites(importedGraph, importedTexture, importedBuffer);
    RenderGraphValidationAccess::Compile(importedGraph);
    ASSERT_TRUE(importedGraph.GetCompileStats().compileValid);

    const RenderGraph::Diagnostics importedDiagnostics =
        importedGraph.GetDiagnostics();
    ASSERT_EQ(importedDiagnostics.resources.size(), 2u);
    EXPECT_EQ(importedDiagnostics.resources[0].estimatedMemoryBytes, maximum);
    EXPECT_EQ(importedDiagnostics.resources[1].estimatedMemoryBytes, maximum);
    EXPECT_EQ(importedDiagnostics.estimatedImportedMemoryBytes, maximum);
    EXPECT_EQ(importedDiagnostics.estimatedUsedImportedMemoryBytes, maximum);

    RenderGraph transientGraph;
    const RGTextureHandle transientTexture = transientGraph.CreateTexture(
        extremeTextureDesc);
    const RGBufferHandle transientBuffer = transientGraph.CreateBuffer(
        extremeBufferDesc);
    addExtremeWrites(transientGraph, transientTexture, transientBuffer);
    RenderGraphValidationAccess::Compile(transientGraph);
    ASSERT_TRUE(transientGraph.GetCompileStats().compileValid);

    const RenderGraph::Diagnostics transientDiagnostics =
        transientGraph.GetDiagnostics();
    ASSERT_EQ(transientDiagnostics.resources.size(), 2u);
    EXPECT_EQ(transientDiagnostics.resources[0].estimatedMemoryBytes, maximum);
    EXPECT_EQ(transientDiagnostics.resources[1].estimatedMemoryBytes, maximum);
    EXPECT_EQ(transientDiagnostics.estimatedTransientMemoryBytes, maximum);
    EXPECT_EQ(transientDiagnostics.estimatedUsedTransientMemoryBytes, maximum);

    FakeDevice aliasingDevice;
    aliasingDevice.MutableCapabilities().supportsExplicitResourceBarriers = true;
    aliasingDevice.MutableCapabilities().supportsExplicitAliasingBarriers = true;
    RenderGraph aliasingGraph;
    RenderGraphValidationAccess::SetDevice(aliasingGraph, &aliasingDevice);
    RenderGraphValidationAccess::SetMemoryAliasingEnabled(aliasingGraph, true);
    const RGTextureHandle aliasingTexture = aliasingGraph.CreateTexture(
        extremeTextureDesc);
    const RGBufferHandle aliasingBuffer = aliasingGraph.CreateBuffer(
        extremeBufferDesc);
    addExtremeWrites(aliasingGraph, aliasingTexture, aliasingBuffer);
    RenderGraphValidationAccess::Compile(aliasingGraph);
    ASSERT_TRUE(aliasingGraph.GetCompileStats().compileValid);
    EXPECT_TRUE(aliasingGraph.IsMemoryAliasingEnabled());
    EXPECT_EQ(aliasingGraph.GetCompileStats().memoryWithoutAliasing, maximum);
    EXPECT_EQ(aliasingGraph.GetCompileStats().memoryWithAliasing, 0u);
    EXPECT_EQ(aliasingGraph.GetCompileStats().aliasedTextureCount, 0u);
    EXPECT_EQ(aliasingGraph.GetCompileStats().aliasedBufferCount, 0u);
}

TEST(RenderGraphValidation, AliasingNeverOverlapsAStillLiveReplacement)
{
    FakeDevice device;
    device.MutableCapabilities().supportsExplicitResourceBarriers = true;
    device.MutableCapabilities().supportsExplicitAliasingBarriers = true;

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RenderGraphValidationAccess::SetMemoryAliasingEnabled(graph, true);

    const RHITextureDesc textureDesc =
        RHITextureDesc::RenderTarget(128, 128, RHIFormat::RGBA16_FLOAT);
    const RGTextureHandle first = graph.CreateTexture(textureDesc);
    const RGTextureHandle liveReplacement = graph.CreateTexture(textureDesc);
    const RGTextureHandle concurrent = graph.CreateTexture(textureDesc);

    graph.AddPass<SimplePassData>(
        "ProduceFirst",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, SimplePassData& data)
        {
            data.colorTarget = builder.Write(first);
        },
        [](const SimplePassData&, RHICommandContext&) {});
    graph.AddPass<SimplePassData>(
        "ReuseFirstAllocation",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, SimplePassData& data)
        {
            data.colorTarget = builder.Write(liveReplacement);
        },
        [](const SimplePassData&, RHICommandContext&) {});

    struct ReadWritePass
    {
        RGTextureHandle input;
        RGTextureHandle output;
    };
    graph.AddPass<ReadWritePass>(
        "KeepReplacementLive",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, ReadWritePass& data)
        {
            data.input = builder.Read(liveReplacement);
            data.output = builder.Write(concurrent);
        },
        [](const ReadWritePass&, RHICommandContext&) {});

    graph.SetExportState(first, RHIResourceState::ShaderResource);
    graph.SetExportState(concurrent, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    const RenderGraph::CompileStats& stats = graph.GetCompileStats();
    ASSERT_GT(stats.memoryWithoutAliasing, 0u);
    EXPECT_EQ(stats.memoryWithoutAliasing % 3u, 0u);
    EXPECT_EQ(stats.memoryWithAliasing * 3u,
              stats.memoryWithoutAliasing * 2u);
    EXPECT_EQ(stats.aliasedTextureCount, 2u);

    FakeCommandContext context;
    RenderGraphValidationAccess::Execute(graph, context);
    EXPECT_EQ(context.aliasingBarriers.size(), 1u);
}

TEST(RenderGraphValidation, ComputePass)
{
    RenderGraph graph;

    RHIBufferDesc bufDesc;
    bufDesc.size = 1024 * 1024;
    bufDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::Structured;
    auto buffer = graph.CreateBuffer(bufDesc);

    struct ComputePassData
    {
        RGBufferHandle buffer;
    };

    graph.AddPass<ComputePassData>(
        "ComputePass",
        RenderGraphPassType::Compute,
        [&](RenderGraphBuilder& builder, ComputePassData& data)
        {
            data.buffer = builder.Write(buffer, RHIResourceState::UnorderedAccess);
        },
        [](const ComputePassData&, RHICommandContext&) {});

    graph.SetExportState(buffer, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
}

TEST(RenderGraphValidation, MixedPasses)
{
    RenderGraph graph;

    RHITextureDesc texDesc = RHITextureDesc::RenderTarget(512, 512, RHIFormat::RGBA16_FLOAT);
    texDesc.usage = RHITextureUsage::RenderTarget | RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess;
    auto texture = graph.CreateTexture(texDesc);

    RHIBufferDesc bufDesc;
    bufDesc.size = 65536;
    bufDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::Structured;
    auto buffer = graph.CreateBuffer(bufDesc);

    // Compute pass
    struct ComputeData { RGBufferHandle buf; };
    graph.AddPass<ComputeData>(
        "ComputePrep",
        RenderGraphPassType::Compute,
        [&](RenderGraphBuilder& builder, ComputeData& data)
        {
            data.buf = builder.Write(buffer, RHIResourceState::UnorderedAccess);
        },
        [](const ComputeData&, RHICommandContext&) {});

    // Graphics pass using compute output
    struct GraphicsData { RGBufferHandle buf; RGTextureHandle tex; };
    graph.AddPass<GraphicsData>(
        "GraphicsRender",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, GraphicsData& data)
        {
            data.buf = builder.Read(buffer);
            data.tex = builder.Write(texture, RHIResourceState::RenderTarget);
        },
        [](const GraphicsData&, RHICommandContext&) {});

    // Post-process compute pass
    struct PostData { RGTextureHandle tex; };
    graph.AddPass<PostData>(
        "ComputePost",
        RenderGraphPassType::Compute,
        [&](RenderGraphBuilder& builder, PostData& data)
        {
            data.tex = builder.Write(texture, RHIResourceState::UnorderedAccess);
        },
        [](const PostData&, RHICommandContext&) {});

    graph.SetExportState(texture, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_EQ(stats.totalPasses, 3u);
    EXPECT_EQ(stats.culledPasses, 0u);
}

TEST(RenderGraphValidation, SubresourceTracking)
{
    RenderGraph graph;

    // Create a texture with multiple mip levels
    RHITextureDesc texDesc;
    texDesc.width = 1024;
    texDesc.height = 1024;
    texDesc.mipLevels = 4;
    texDesc.format = RHIFormat::RGBA16_FLOAT;
    texDesc.usage = RHITextureUsage::RenderTarget | RHITextureUsage::ShaderResource;
    auto texture = graph.CreateTexture(texDesc);

    // Write to mip 0
    struct MipPassData { RGTextureHandle mip; };
    graph.AddPass<MipPassData>(
        "WriteMip0",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, MipPassData& data)
        {
            data.mip = builder.WriteMip(texture, 0);
        },
        [](const MipPassData&, RHICommandContext&) {});

    // Read mip 0, write mip 1
    struct MipCopyData { RGTextureHandle src; RGTextureHandle dst; };
    graph.AddPass<MipCopyData>(
        "CopyMip0to1",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, MipCopyData& data)
        {
            data.src = builder.ReadMip(texture, 0);
            data.dst = builder.WriteMip(texture, 1);
        },
        [](const MipCopyData&, RHICommandContext&) {});

    graph.SetExportState(texture, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
}

TEST(RenderGraphValidation, BufferRanges)
{
    RenderGraph graph;

    RHIBufferDesc bufDesc;
    bufDesc.size = 1024 * 1024;  // 1 MB
    bufDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
    FakeBuffer backingBuffer(bufDesc);
    auto buffer = RenderGraphValidationAccess::ImportBuffer(graph, &backingBuffer, RHIResourceState::ShaderResource);

    struct RangePassData { RGBufferHandle range; };

    // Pass 1: Read first half
    graph.AddPass<RangePassData>(
        "ReadFirstHalf",
        RenderGraphPassType::Compute,
        [&](RenderGraphBuilder& builder, RangePassData& data)
        {
            data.range = builder.Read(buffer.Range(0, 512 * 1024));
        },
        [](const RangePassData&, RHICommandContext&) {});

    // Pass 2: Read second half
    graph.AddPass<RangePassData>(
        "ReadSecondHalf",
        RenderGraphPassType::Compute,
        [&](RenderGraphBuilder& builder, RangePassData& data)
        {
            data.range = builder.Read(buffer.Range(512 * 1024, 512 * 1024));
        },
        [](const RangePassData&, RHICommandContext&) {});

    graph.SetExportState(buffer, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
}

TEST(RenderGraphValidation, RangeToWholeDepthKeepsReadTransitions)
{
    using State = RHIResourceState;
    FakeDevice device;
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);

    auto desc = RHITextureDesc::DepthStencil(64, 64, RHIFormat::D32_FLOAT);
    desc.usage = desc.usage | RHITextureUsage::ShaderResource | RHITextureUsage::CopySrc;
    FakeTexture texture(desc);
    const auto depth = RenderGraphValidationAccess::ImportTexture(
        graph, &texture, State::Common);
    auto copyDepth = depth;
    copyDepth.hasSubresourceRange = true;
    copyDepth.subresourceRange = {0, 1, 0, 1, RHITextureAspect::Depth};

    RHIBufferDesc orderDesc;
    orderDesc.size = 16;
    orderDesc.usage = RHIBufferUsage::UnorderedAccess;
    FakeBuffer orderBuffer(orderDesc);
    const auto order = RenderGraphValidationAccess::ImportBuffer(
        graph, &orderBuffer, State::Common);

    struct PassData {};
    std::vector<std::string> executed;
    const auto add = [&](const char* name, RGTextureHandle handle, State state)
    {
        graph.AddPass<PassData>(
            name, RenderGraphPassType::Graphics,
            [=](RenderGraphBuilder& builder, PassData&)
            {
                // Successive writes to an imported buffer pin and order the read passes.
                builder.Write(order, State::UnorderedAccess);
                if (state == State::DepthWrite)
                    builder.Write(handle, state);
                else
                    builder.Read(handle, state, RHIShaderStage::Pixel);
            },
            [&, name](const PassData&, RHICommandContext&) { executed.emplace_back(name); });
    };

    add("WriteDepth", depth, State::DepthWrite);
    add("CopyDepthRange", copyDepth, State::CopySource);
    add("SampleDepth", depth, State::ShaderResource);
    add("ReadDepth", depth, State::DepthRead);
    add("SampleDepthAgain", depth, State::ShaderResource);

    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    FakeCommandContext commands;
    RenderGraphValidationAccess::Execute(graph, commands);
    EXPECT_EQ((std::vector<std::string>{"WriteDepth", "CopyDepthRange", "SampleDepth",
                                       "ReadDepth", "SampleDepthAgain"}), executed);

    const auto hasTransition = [&](State before, State after, uint32 mipCount, uint32 layerCount)
    {
        return std::any_of(commands.textureBarriers.begin(), commands.textureBarriers.end(),
            [&](const RHITextureBarrier& barrier)
            {
                return barrier.texture == &texture && barrier.stateBefore == before &&
                       barrier.stateAfter == after &&
                       barrier.subresourceRange.aspect == RHITextureAspect::Depth &&
                       barrier.subresourceRange.mipLevelCount == mipCount &&
                       barrier.subresourceRange.arrayLayerCount == layerCount;
            });
    };
    EXPECT_TRUE(hasTransition(State::DepthWrite, State::CopySource, 1, 1));
    EXPECT_TRUE(hasTransition(State::CopySource, State::ShaderResource, 1, 1));
    EXPECT_TRUE(hasTransition(State::ShaderResource, State::DepthRead, RVX_ALL_MIPS, RVX_ALL_LAYERS));
    EXPECT_TRUE(hasTransition(State::DepthRead, State::ShaderResource, RVX_ALL_MIPS, RVX_ALL_LAYERS));
}

TEST(RenderGraphValidation, RangeToWholeBufferKeepsReadTransitions)
{
    using State = RHIResourceState;
    FakeDevice device;
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);

    RHIBufferDesc desc;
    desc.size = 256;
    desc.usage = RHIBufferUsage::CopyDst | RHIBufferUsage::CopySrc | RHIBufferUsage::ShaderResource;
    FakeBuffer buffer(desc);
    const auto input = RenderGraphValidationAccess::ImportBuffer(graph, &buffer, State::Common);

    RHIBufferDesc orderDesc;
    orderDesc.size = 16;
    orderDesc.usage = RHIBufferUsage::UnorderedAccess;
    FakeBuffer orderBuffer(orderDesc);
    const auto order = RenderGraphValidationAccess::ImportBuffer(
        graph, &orderBuffer, State::Common);

    struct PassData {};
    std::vector<std::string> executed;
    const auto add = [&](const char* name, RGBufferHandle handle, State state)
    {
        graph.AddPass<PassData>(
            name, RenderGraphPassType::Graphics,
            [=](RenderGraphBuilder& builder, PassData&)
            {
                builder.Write(order, State::UnorderedAccess);
                if (state == State::CopyDest)
                    builder.Write(handle, state);
                else
                    builder.Read(handle, state, RHIShaderStage::Pixel);
            },
            [&, name](const PassData&, RHICommandContext&) { executed.emplace_back(name); });
    };

    add("WriteInput", input, State::CopyDest);
    add("ReadInputRange", input.Range(0, 128), State::CopySource);
    add("SampleInput", input, State::ShaderResource);
    add("ReadInputWhole", input, State::CopySource);
    add("SampleInputAgain", input, State::ShaderResource);

    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    ASSERT_TRUE(graph.GetCompileStats().bufferRangeBarriersSupported);
    FakeCommandContext commands;
    RenderGraphValidationAccess::Execute(graph, commands);
    EXPECT_EQ((std::vector<std::string>{"WriteInput", "ReadInputRange", "SampleInput",
                                       "ReadInputWhole", "SampleInputAgain"}), executed);

    const auto hasTransition = [&](State before, State after, uint64 offset, uint64 size)
    {
        return std::any_of(commands.bufferBarriers.begin(), commands.bufferBarriers.end(),
            [&](const RHIBufferBarrier& barrier)
            {
                return barrier.buffer == &buffer && barrier.stateBefore == before &&
                       barrier.stateAfter == after && barrier.offset == offset && barrier.size == size;
            });
    };
    EXPECT_TRUE(hasTransition(State::CopyDest, State::CopySource, 0, 128));
    EXPECT_TRUE(hasTransition(State::CopySource, State::ShaderResource, 0, 128));
    EXPECT_TRUE(hasTransition(State::CopyDest, State::ShaderResource, 128, 128));
    EXPECT_TRUE(hasTransition(State::ShaderResource, State::CopySource, 0, RVX_WHOLE_SIZE));
    EXPECT_TRUE(hasTransition(State::CopySource, State::ShaderResource, 0, RVX_WHOLE_SIZE));
}

TEST(RenderGraphValidation, CrossPassSubresourceBarriersAreNotDropped)
{
    RenderGraph graph;

    RHITextureDesc texDesc;
    texDesc.width = 256;
    texDesc.height = 256;
    texDesc.mipLevels = 2;
    texDesc.format = RHIFormat::RGBA8_UNORM;
    texDesc.usage = RHITextureUsage::RenderTarget | RHITextureUsage::ShaderResource;
    FakeTexture texture(texDesc);

    auto imported = RenderGraphValidationAccess::ImportTexture(graph, &texture, RHIResourceState::Common);

    struct MipPassData
    {
        RGTextureHandle mip;
    };

    graph.AddPass<MipPassData>(
        "WriteMip0",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, MipPassData& data)
        {
            data.mip = builder.WriteMip(imported, 0);
        },
        [](const MipPassData&, RHICommandContext&) {});

    graph.AddPass<MipPassData>(
        "WriteMip1",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, MipPassData& data)
        {
            data.mip = builder.WriteMip(imported, 1);
        },
        [](const MipPassData&, RHICommandContext&) {});

    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_EQ(stats.totalPasses, 2u);
    EXPECT_EQ(stats.textureBarrierCount, 2u);
    EXPECT_EQ(stats.crossPassMergedBarrierCount, 0u);
}

TEST(RenderGraphValidation, CrossPassBufferRangeBarriersAreNotDropped)
{
    RenderGraph graph;

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
    FakeBuffer buffer(bufferDesc);

    auto imported = RenderGraphValidationAccess::ImportBuffer(graph, &buffer, RHIResourceState::Common);

    struct RangePassData
    {
        RGBufferHandle range;
    };

    graph.AddPass<RangePassData>(
        "WriteFirstHalf",
        RenderGraphPassType::Compute,
        [&](RenderGraphBuilder& builder, RangePassData& data)
        {
            data.range = builder.Write(imported.Range(0, 512), RHIResourceState::UnorderedAccess);
        },
        [](const RangePassData&, RHICommandContext&) {});

    graph.AddPass<RangePassData>(
        "WriteSecondHalf",
        RenderGraphPassType::Compute,
        [&](RenderGraphBuilder& builder, RangePassData& data)
        {
            data.range = builder.Write(imported.Range(512, 512), RHIResourceState::UnorderedAccess);
        },
        [](const RangePassData&, RHICommandContext&) {});

    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_EQ(stats.totalPasses, 2u);
    EXPECT_EQ(stats.bufferBarrierCount, 2u);
    EXPECT_EQ(stats.crossPassMergedBarrierCount, 0u);
}

TEST(RenderGraphValidation, ReadBeforeWriteHazardPreservesExecutionOrder)
{
    RenderGraph graph;

    // Imported resources start initialized from their external state. This test
    // verifies a valid imported read before a later graph write, not a transient
    // read-before-write hazard.
    RHITextureDesc texDesc = RHITextureDesc::RenderTarget(128, 128, RHIFormat::RGBA8_UNORM);
    FakeTexture textureA(texDesc);
    FakeTexture textureB(texDesc);
    FakeTexture textureC(texDesc);

    auto a = RenderGraphValidationAccess::ImportTexture(graph, &textureA, RHIResourceState::ShaderResource);
    auto b = RenderGraphValidationAccess::ImportTexture(graph, &textureB, RHIResourceState::Common);
    auto c = RenderGraphValidationAccess::ImportTexture(graph, &textureC, RHIResourceState::Common);

    std::vector<std::string> executed;

    graph.AddPass<SimplePassData>(
        "ProduceB",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, SimplePassData& data)
        {
            data.colorTarget = builder.Write(b, RHIResourceState::RenderTarget);
        },
        [&executed](const SimplePassData&, RHICommandContext&)
        {
            executed.push_back("ProduceB");
        });

    struct ReadAWriteCData
    {
        RGTextureHandle inputA;
        RGTextureHandle inputB;
        RGTextureHandle outputC;
    };

    graph.AddPass<ReadAWriteCData>(
        "ReadAWriteC",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, ReadAWriteCData& data)
        {
            data.inputB = builder.Read(b);
            data.inputA = builder.Read(a);
            data.outputC = builder.Write(c, RHIResourceState::RenderTarget);
        },
        [&executed](const ReadAWriteCData&, RHICommandContext&)
        {
            executed.push_back("ReadAWriteC");
        });

    graph.AddPass<SimplePassData>(
        "WriteA",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, SimplePassData& data)
        {
            data.colorTarget = builder.Write(a, RHIResourceState::RenderTarget);
        },
        [&executed](const SimplePassData&, RHICommandContext&)
        {
            executed.push_back("WriteA");
        });

    graph.SetExportState(c, RHIResourceState::ShaderResource);
    graph.SetExportState(a, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_TRUE(stats.compileValid);
    EXPECT_EQ(stats.readBeforeWriteHazardCount, 0u);
    EXPECT_EQ(stats.uninitializedExportCount, 0u);

    FakeCommandContext ctx;
    RenderGraphValidationAccess::Execute(graph, ctx);

    EXPECT_EQ(executed.size(), static_cast<size_t>(3));
    EXPECT_EQ(executed[0], std::string("ProduceB"));
    EXPECT_EQ(executed[1], std::string("ReadAWriteC"));
    EXPECT_EQ(executed[2], std::string("WriteA"));
}

TEST(RenderGraphValidation, TransientTextureReadBeforeWriteFailsCompileAndDoesNotExecute)
{
    RenderGraph graph;

    RHITextureDesc texDesc = RHITextureDesc::RenderTarget(128, 128, RHIFormat::RGBA8_UNORM);
    auto input = graph.CreateTexture(texDesc);
    auto output = graph.CreateTexture(texDesc);
    bool executed = false;

    struct TextureHazardData
    {
        RGTextureHandle input;
        RGTextureHandle output;
    };

    graph.AddPass<TextureHazardData>(
        "ReadUnwrittenTexture",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, TextureHazardData& data)
        {
            data.input = builder.Read(input);
            data.output = builder.Write(output, RHIResourceState::RenderTarget);
        },
        [&](const TextureHazardData&, RHICommandContext&)
        {
            executed = true;
        });

    graph.SetExportState(output, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_FALSE(stats.compileValid);
    EXPECT_EQ(stats.readBeforeWriteHazardCount, 1u);
    EXPECT_EQ(stats.uninitializedExportCount, 0u);
    EXPECT_EQ(stats.validationErrorCount, 1u);
    EXPECT_FALSE(stats.executionOrderFallbackUsed);

    FakeCommandContext ctx;
    RenderGraphValidationAccess::Execute(graph, ctx);
    EXPECT_FALSE(executed);
}

TEST(RenderGraphValidation, TransientBufferReadBeforeWriteFailsCompile)
{
    RenderGraph graph;

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
    auto input = graph.CreateBuffer(bufferDesc);
    auto output = graph.CreateBuffer(bufferDesc);
    bool executed = false;

    struct BufferHazardData
    {
        RGBufferHandle input;
        RGBufferHandle output;
    };

    graph.AddPass<BufferHazardData>(
        "ReadUnwrittenBuffer",
        RenderGraphPassType::Compute,
        [&](RenderGraphBuilder& builder, BufferHazardData& data)
        {
            data.input = builder.Read(input);
            data.output = builder.Write(output, RHIResourceState::UnorderedAccess);
        },
        [&](const BufferHazardData&, RHICommandContext&)
        {
            executed = true;
        });

    graph.SetExportState(output, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_FALSE(stats.compileValid);
    EXPECT_EQ(stats.readBeforeWriteHazardCount, 1u);
    EXPECT_EQ(stats.uninitializedExportCount, 0u);
    EXPECT_EQ(stats.validationErrorCount, 1u);

    FakeCommandContext ctx;
    RenderGraphValidationAccess::Execute(graph, ctx);
    EXPECT_FALSE(executed);
}

TEST(RenderGraphValidation, TransientReadWriteBeforeInitializationFailsCompile)
{
    RenderGraph graph;

    RHITextureDesc texDesc = RHITextureDesc::RenderTarget(64, 64, RHIFormat::RGBA8_UNORM);
    texDesc.usage = RHITextureUsage::RenderTarget | RHITextureUsage::UnorderedAccess;
    auto texture = graph.CreateTexture(texDesc);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
    auto buffer = graph.CreateBuffer(bufferDesc);

    struct TextureReadWriteData
    {
        RGTextureHandle texture;
    };
    struct BufferReadWriteData
    {
        RGBufferHandle buffer;
    };

    graph.AddPass<TextureReadWriteData>(
        "ReadWriteUnwrittenTexture",
        RenderGraphPassType::Compute,
        [&](RenderGraphBuilder& builder, TextureReadWriteData& data)
        {
            data.texture = builder.ReadWrite(texture);
        },
        [](const TextureReadWriteData&, RHICommandContext&) {});

    graph.AddPass<BufferReadWriteData>(
        "ReadWriteUnwrittenBuffer",
        RenderGraphPassType::Compute,
        [&](RenderGraphBuilder& builder, BufferReadWriteData& data)
        {
            data.buffer = builder.ReadWrite(buffer);
        },
        [](const BufferReadWriteData&, RHICommandContext&) {});

    graph.SetExportState(texture, RHIResourceState::ShaderResource);
    graph.SetExportState(buffer, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_FALSE(stats.compileValid);
    EXPECT_EQ(stats.readBeforeWriteHazardCount, 2u);
    EXPECT_EQ(stats.uninitializedExportCount, 0u);
    EXPECT_EQ(stats.validationErrorCount, 2u);
}

TEST(RenderGraphValidation, TransientExportWithoutProducerFailsCompile)
{
    RenderGraph graph;

    RHITextureDesc texDesc = RHITextureDesc::RenderTarget(64, 64, RHIFormat::RGBA8_UNORM);
    auto texture = graph.CreateTexture(texDesc);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::Structured;
    auto buffer = graph.CreateBuffer(bufferDesc);

    graph.SetExportState(texture, RHIResourceState::ShaderResource);
    graph.SetExportState(buffer, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_FALSE(stats.compileValid);
    EXPECT_EQ(stats.readBeforeWriteHazardCount, 0u);
    EXPECT_EQ(stats.uninitializedExportCount, 2u);
    EXPECT_EQ(stats.validationErrorCount, 2u);
}

TEST(RenderGraphValidation, CulledTransientReadBeforeWriteDoesNotInvalidateGraph)
{
    RenderGraph graph;

    RHITextureDesc texDesc = RHITextureDesc::RenderTarget(64, 64, RHIFormat::RGBA8_UNORM);
    auto unusedInput = graph.CreateTexture(texDesc);
    auto unusedOutput = graph.CreateTexture(texDesc);
    auto finalOutput = graph.CreateTexture(texDesc);

    struct TextureHazardData
    {
        RGTextureHandle input;
        RGTextureHandle output;
    };

    graph.AddPass<TextureHazardData>(
        "CulledReadUnwrittenTexture",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, TextureHazardData& data)
        {
            data.input = builder.Read(unusedInput);
            data.output = builder.Write(unusedOutput, RHIResourceState::RenderTarget);
        },
        [](const TextureHazardData&, RHICommandContext&) {});

    graph.AddPass<SimplePassData>(
        "ProduceFinal",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, SimplePassData& data)
        {
            data.colorTarget = builder.Write(finalOutput, RHIResourceState::RenderTarget);
        },
        [](const SimplePassData&, RHICommandContext&) {});

    graph.SetExportState(finalOutput, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_TRUE(stats.compileValid);
    EXPECT_EQ(stats.readBeforeWriteHazardCount, 0u);
    EXPECT_EQ(stats.uninitializedExportCount, 0u);
    EXPECT_EQ(stats.validationErrorCount, 0u);
    EXPECT_EQ(stats.culledPasses, 1u);
}

TEST(RenderGraphValidation, LifetimeHazardStatsResetAfterClear)
{
    RenderGraph graph;

    RHITextureDesc texDesc = RHITextureDesc::RenderTarget(64, 64, RHIFormat::RGBA8_UNORM);
    auto unwritten = graph.CreateTexture(texDesc);
    graph.SetExportState(unwritten, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    EXPECT_FALSE(graph.GetCompileStats().compileValid);
    EXPECT_EQ(graph.GetCompileStats().uninitializedExportCount, 1u);

    RenderGraphValidationAccess::Reset(graph);
    auto written = graph.CreateTexture(texDesc);
    graph.AddPass<SimplePassData>(
        "ProduceWrittenTexture",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, SimplePassData& data)
        {
            data.colorTarget = builder.Write(written, RHIResourceState::RenderTarget);
        },
        [](const SimplePassData&, RHICommandContext&) {});

    graph.SetExportState(written, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_TRUE(stats.compileValid);
    EXPECT_EQ(stats.readBeforeWriteHazardCount, 0u);
    EXPECT_EQ(stats.uninitializedExportCount, 0u);
    EXPECT_EQ(stats.validationErrorCount, 0u);
}

TEST(RenderGraphValidation, GraphicsOnlyModeKeepsComputePassAccessOnGraphicsDomain)
{
    FakeDevice device;
    device.MutableCapabilities().supportsAsyncCompute = true;
    device.MutableCapabilities().supportsExplicitQueueFenceSignal = true;
    device.MutableCapabilities().supportsQueueFenceWait = true;

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    EXPECT_EQ(graph.GetQueueExecutionMode(),
              RenderGraph::QueueExecutionMode::GraphicsOnly);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::Structured |
        RHIBufferUsage::UnorderedAccess;
    FakeBuffer buffer(bufferDesc);
    const RGBufferHandle imported = RenderGraphValidationAccess::ImportBuffer(graph,
        &buffer, RHIResourceState::Common);

    struct ComputeData
    {
        RGBufferHandle buffer;
    };
    graph.AddPass<ComputeData>(
        "GraphicsOnlyCompute",
        RenderGraphPassType::Compute,
        [imported](RenderGraphBuilder& builder, ComputeData& data)
        {
            data.buffer = builder.Write(
                imported, RHIResourceState::UnorderedAccess);
        },
        [](const ComputeData&, RHICommandContext&) {});
    graph.SetExportState(imported, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    const RenderGraph::Diagnostics planned = graph.GetDiagnostics();
    ASSERT_EQ(planned.passes.size(), 1u);
    EXPECT_EQ(planned.passes[0].plannedExecutionQueue,
              RenderGraph::DiagnosticExecutionQueue::Graphics);
    ASSERT_EQ(planned.passes[0].usages.size(), 1u);
    EXPECT_EQ(planned.passes[0].usages[0].desiredAccess.domain,
              GPUQueueDomain::Graphics);
    EXPECT_EQ(planned.plannedComputeBatchCount, 0u);

    FakeCommandContext graphicsCtx;
    RenderGraphValidationAccess::Execute(graph, graphicsCtx);
    EXPECT_EQ(graph.GetCompileStats().executionQueueMismatchCount, 0u);
    EXPECT_EQ(graph.GetCompileStats().lastExecutedPassCount, 1u);
}





TEST(RenderGraphValidation, DiagnosticsReportsReadyListPlannedQueueBatches)
{
    FakeDevice device;
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsAsyncCompute = true;
    capabilities.supportsDefaultQueueFenceSignal = true;
    capabilities.supportsQueueSubmissionPlan = true;
    capabilities.queueTopology.logicalQueueDomains = {
        GPUQueueDomain::Graphics,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Copy};
    capabilities.queueTopology.activeDomainCount = 3;

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(graph,
        RenderGraph::QueueExecutionMode::MultiQueue));

    RHIBufferDesc graphicsBufferDesc;
    graphicsBufferDesc.size = 1024;
    graphicsBufferDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
    FakeBuffer graphicsBuffer(graphicsBufferDesc);

    RHIBufferDesc computeBufferDesc;
    computeBufferDesc.size = 1024;
    computeBufferDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
    FakeBuffer computeBuffer(computeBufferDesc);

    RGBufferHandle graphicsResource = RenderGraphValidationAccess::ImportBuffer(graph, &graphicsBuffer, RHIResourceState::Common);
    RGBufferHandle computeResource = RenderGraphValidationAccess::ImportBuffer(graph,
        &computeBuffer,
        MakeRHIBufferAccessSnapshot(
            RHIResourceState::Common,
            RHIShaderStage::None,
            GPUQueueDomain::Compute,
            RHIContentValidity::Valid));

    struct BufferPassData
    {
        RGBufferHandle buffer;
    };

    graph.AddPass<BufferPassData>(
        "PlanGraphicsProduce",
        RenderGraphPassType::Graphics,
        [graphicsResource](RenderGraphBuilder& builder, BufferPassData& data)
        {
            data.buffer = builder.Write(graphicsResource, RHIResourceState::UnorderedAccess);
        },
        [](const BufferPassData&, RHICommandContext&) {});

    graph.AddPass<BufferPassData>(
        "PlanComputeIndependent",
        RenderGraphPassType::Compute,
        [computeResource](RenderGraphBuilder& builder, BufferPassData& data)
        {
            data.buffer = builder.Write(computeResource, RHIResourceState::UnorderedAccess);
        },
        [](const BufferPassData&, RHICommandContext&) {});

    graph.AddPass<BufferPassData>(
        "PlanGraphicsConsume",
        RenderGraphPassType::Graphics,
        [graphicsResource](RenderGraphBuilder& builder, BufferPassData& data)
        {
            data.buffer = builder.ReadWrite(graphicsResource);
        },
        [](const BufferPassData&, RHICommandContext&) {});

    graph.SetExportState(graphicsResource, RHIResourceState::ShaderResource);
    graph.SetExportState(computeResource, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    RenderGraph::Diagnostics diagnostics = graph.GetDiagnostics();
    ASSERT_EQ(diagnostics.plannedQueueBatches.size(), 4u);
    EXPECT_EQ(diagnostics.plannedQueueBatchCount, 4u);
    EXPECT_EQ(diagnostics.plannedDependencyLevelCount, 3u);
    EXPECT_EQ(diagnostics.plannedComputeBatchCount, 1u);
    EXPECT_EQ(diagnostics.plannedAsyncOverlapCandidateLevelCount, 1u);
    EXPECT_EQ(diagnostics.plannedQueueSyncCount, 1u);
    EXPECT_EQ(diagnostics.plannedCrossQueueSyncCount, 0u);
    ASSERT_EQ(diagnostics.plannedQueueSyncs.size(), 1u);
    EXPECT_EQ(diagnostics.plannedQueueSyncs[0].reason,
              RenderGraph::DiagnosticSyncReason::FinalQueueJoin);
    EXPECT_EQ(diagnostics.plannedQueueBatches[0].dependencyLevel, 0u);
    EXPECT_EQ(diagnostics.plannedQueueBatches[0].queue, RenderGraph::DiagnosticExecutionQueue::Graphics);
    EXPECT_EQ(diagnostics.plannedQueueBatches[0].passIndices, std::vector<uint32>({0u}));
    EXPECT_EQ(diagnostics.plannedQueueBatches[1].dependencyLevel, 0u);
    EXPECT_EQ(diagnostics.plannedQueueBatches[1].queue, RenderGraph::DiagnosticExecutionQueue::Compute);
    EXPECT_EQ(diagnostics.plannedQueueBatches[1].passIndices, std::vector<uint32>({1u}));
    EXPECT_EQ(diagnostics.plannedQueueBatches[2].dependencyLevel, 1u);
    EXPECT_EQ(diagnostics.plannedQueueBatches[2].queue, RenderGraph::DiagnosticExecutionQueue::Graphics);
    EXPECT_EQ(diagnostics.plannedQueueBatches[2].passIndices, std::vector<uint32>({2u}));
    EXPECT_TRUE(diagnostics.plannedQueueBatches[3].syntheticTerminal);
    EXPECT_EQ(diagnostics.plannedQueueBatches[3].queue,
              RenderGraph::DiagnosticExecutionQueue::Graphics);
    EXPECT_TRUE(diagnostics.plannedQueueBatches[3].passIndices.empty());

    EXPECT_TRUE(diagnostics.queueBatches.empty());
    EXPECT_TRUE(diagnostics.queueSyncs.empty());

    std::string dump = graph.ExportDiagnosticsText();
    EXPECT_NE(dump.find("Planned Queue Batches"), std::string::npos);
    EXPECT_NE(dump.find("plannedBatches=4"), std::string::npos);
    EXPECT_NE(dump.find("plannedOverlapLevels=1"), std::string::npos);
    EXPECT_NE(dump.find("plannedSyncs=1"), std::string::npos);
    EXPECT_NE(dump.find("[0] level=0 queue=Graphics passes=[0]"), std::string::npos);
    EXPECT_NE(dump.find("[1] level=0 queue=Compute passes=[1]"), std::string::npos);
    EXPECT_NE(dump.find("[2] level=1 queue=Graphics passes=[2]"), std::string::npos);
}

TEST(RenderGraphValidation, DiagnosticsReportsPlannedSubmissionSyncGraph)
{
    FakeDevice device;
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsAsyncCompute = true;
    capabilities.supportsDefaultQueueFenceSignal = true;
    capabilities.supportsQueueSubmissionPlan = true;
    capabilities.queueTopology.logicalQueueDomains = {
        GPUQueueDomain::Graphics,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Copy};
    capabilities.queueTopology.activeDomainCount = 3;
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(graph,
        RenderGraph::QueueExecutionMode::MultiQueue));

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
    FakeBuffer buffer(bufferDesc);

    RGBufferHandle imported = RenderGraphValidationAccess::ImportBuffer(graph, &buffer, RHIResourceState::Common);

    struct BufferPassData
    {
        RGBufferHandle buffer;
    };

    graph.AddPass<BufferPassData>(
        "PlannedSyncGraphicsProduce",
        RenderGraphPassType::Graphics,
        [imported](RenderGraphBuilder& builder, BufferPassData& data)
        {
            data.buffer = builder.Write(imported, RHIResourceState::UnorderedAccess);
        },
        [](const BufferPassData&, RHICommandContext&) {});

    graph.AddPass<BufferPassData>(
        "PlannedSyncComputeConsume",
        RenderGraphPassType::Compute,
        [imported](RenderGraphBuilder& builder, BufferPassData& data)
        {
            data.buffer = builder.ReadWrite(imported);
        },
        [](const BufferPassData&, RHICommandContext&) {});

    graph.SetExportState(imported, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    RenderGraph::Diagnostics diagnostics = graph.GetDiagnostics();
    ASSERT_EQ(diagnostics.plannedQueueBatches.size(), 3u);
    EXPECT_EQ(diagnostics.plannedQueueBatches[0].queue, RenderGraph::DiagnosticExecutionQueue::Graphics);
    EXPECT_EQ(diagnostics.plannedQueueBatches[0].passIndices, std::vector<uint32>({0u}));
    EXPECT_TRUE(diagnostics.plannedQueueBatches[0].prerequisiteSyncIndices.empty());
    EXPECT_EQ(diagnostics.plannedQueueBatches[1].queue, RenderGraph::DiagnosticExecutionQueue::Compute);
    EXPECT_EQ(diagnostics.plannedQueueBatches[1].passIndices, std::vector<uint32>({1u}));
    EXPECT_EQ(diagnostics.plannedQueueBatches[1].prerequisiteSyncIndices, std::vector<uint32>({0u}));
    EXPECT_TRUE(diagnostics.plannedQueueBatches[2].syntheticTerminal);
    EXPECT_EQ(diagnostics.plannedQueueBatches[2].prerequisiteSyncIndices,
              std::vector<uint32>({1u}));

    ASSERT_EQ(diagnostics.plannedQueueSyncs.size(), 2u);
    EXPECT_EQ(diagnostics.plannedQueueSyncCount, 2u);
    EXPECT_EQ(diagnostics.plannedCrossQueueSyncCount, 1u);
    EXPECT_EQ(diagnostics.plannedQueueSyncCoveredCount, 0u);
    EXPECT_EQ(diagnostics.plannedQueueSyncUncoveredCount, 2u);
    EXPECT_EQ(diagnostics.plannedQueueSyncs[0].syncIndex, 0u);
    EXPECT_EQ(diagnostics.plannedQueueSyncs[0].sourceBatchIndex, 0u);
    EXPECT_EQ(diagnostics.plannedQueueSyncs[0].targetBatchIndex, 1u);
    EXPECT_EQ(diagnostics.plannedQueueSyncs[0].sourceQueue, RenderGraph::DiagnosticExecutionQueue::Graphics);
    EXPECT_EQ(diagnostics.plannedQueueSyncs[0].targetQueue, RenderGraph::DiagnosticExecutionQueue::Compute);
    EXPECT_EQ(diagnostics.plannedQueueSyncs[0].reason, RenderGraph::DiagnosticSyncReason::CrossQueueDependency);
    EXPECT_EQ(diagnostics.plannedQueueSyncs[0].sourcePassIndex, 0u);
    EXPECT_EQ(diagnostics.plannedQueueSyncs[0].targetPassIndex, 1u);
    EXPECT_FALSE(diagnostics.plannedQueueSyncs[0].coveredByActualSync);
    EXPECT_EQ(diagnostics.plannedQueueSyncs[0].actualSyncIndex, RVX_INVALID_INDEX);
    EXPECT_EQ(diagnostics.plannedQueueSyncs[1].reason,
              RenderGraph::DiagnosticSyncReason::FinalQueueJoin);
    EXPECT_EQ(diagnostics.plannedQueueSyncs[1].sourceBatchIndex, 1u);
    EXPECT_EQ(diagnostics.plannedQueueSyncs[1].targetBatchIndex, 2u);
    EXPECT_EQ(diagnostics.actualQueueSyncCount, 0u);

    std::string dump = graph.ExportDiagnosticsText();
    EXPECT_NE(dump.find("Planned Queue Syncs"), std::string::npos);
    EXPECT_NE(dump.find("plannedSyncs=2"), std::string::npos);
    EXPECT_NE(dump.find("plannedCrossQueueSyncs=1"), std::string::npos);
    EXPECT_NE(dump.find("plannedUncoveredSyncs=2"), std::string::npos);
    EXPECT_NE(dump.find("[1] level=1 queue=Compute passes=[1] prerequisites=[0]"), std::string::npos);
    EXPECT_NE(dump.find("batch0 Graphics -> batch1 Compute reason=CrossQueueDependency"), std::string::npos);
}

TEST(RenderGraphValidation, SubmissionPlanExposesReusableReadyListPlan)
{
    FakeDevice device;
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsAsyncCompute = true;
    capabilities.supportsDefaultQueueFenceSignal = true;
    capabilities.supportsQueueSubmissionPlan = true;
    capabilities.queueTopology.logicalQueueDomains = {
        GPUQueueDomain::Graphics,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Copy};
    capabilities.queueTopology.activeDomainCount = 3;
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(graph,
        RenderGraph::QueueExecutionMode::MultiQueue));

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
    FakeBuffer buffer(bufferDesc);

    RGBufferHandle imported = RenderGraphValidationAccess::ImportBuffer(graph, &buffer, RHIResourceState::Common);

    struct BufferPassData
    {
        RGBufferHandle buffer;
    };

    graph.AddPass<BufferPassData>(
        "PlanApiGraphicsProduce",
        RenderGraphPassType::Graphics,
        [imported](RenderGraphBuilder& builder, BufferPassData& data)
        {
            data.buffer = builder.Write(imported, RHIResourceState::UnorderedAccess);
        },
        [](const BufferPassData&, RHICommandContext&) {});

    graph.AddPass<BufferPassData>(
        "PlanApiComputeConsume",
        RenderGraphPassType::Compute,
        [imported](RenderGraphBuilder& builder, BufferPassData& data)
        {
            data.buffer = builder.ReadWrite(imported);
        },
        [](const BufferPassData&, RHICommandContext&) {});

    graph.SetExportState(imported, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    RenderGraph::SubmissionPlan plan = graph.GetSubmissionPlan();
    ASSERT_EQ(plan.queueBatches.size(), 3u);
    EXPECT_EQ(plan.queueBatchCount, 3u);
    EXPECT_EQ(plan.dependencyLevelCount, 3u);
    EXPECT_EQ(plan.computeBatchCount, 1u);
    EXPECT_EQ(plan.asyncOverlapCandidateLevelCount, 0u);
    ASSERT_EQ(plan.queueSyncs.size(), 2u);
    EXPECT_EQ(plan.queueSyncCount, 2u);
    EXPECT_EQ(plan.crossQueueSyncCount, 1u);
    EXPECT_EQ(plan.queueBatches[1].prerequisiteSyncIndices, std::vector<uint32>({0u}));
    EXPECT_EQ(plan.queueSyncs[0].sourceBatchIndex, 0u);
    EXPECT_EQ(plan.queueSyncs[0].targetBatchIndex, 1u);
    EXPECT_EQ(plan.queueSyncs[0].sourcePassIndex, 0u);
    EXPECT_EQ(plan.queueSyncs[0].targetPassIndex, 1u);
    EXPECT_EQ(plan.terminalGraphicsBatchIndex, 2u);
    EXPECT_TRUE(plan.queueBatches[2].syntheticTerminal);
    EXPECT_EQ(plan.queueBatches[2].prerequisiteBatchIndices,
              std::vector<uint32>({1u}));

    RenderGraph::Diagnostics diagnostics = graph.GetDiagnostics();
    EXPECT_EQ(diagnostics.plannedQueueBatchCount, plan.queueBatchCount);
    EXPECT_EQ(diagnostics.plannedDependencyLevelCount, plan.dependencyLevelCount);
    EXPECT_EQ(diagnostics.plannedComputeBatchCount, plan.computeBatchCount);
    EXPECT_EQ(diagnostics.plannedQueueSyncCount, plan.queueSyncCount);
    EXPECT_EQ(diagnostics.plannedCrossQueueSyncCount, plan.crossQueueSyncCount);
    ASSERT_EQ(diagnostics.plannedQueueBatches.size(), plan.queueBatches.size());
    ASSERT_EQ(diagnostics.plannedQueueSyncs.size(), plan.queueSyncs.size());
    EXPECT_EQ(diagnostics.plannedQueueBatches[0].passIndices, plan.queueBatches[0].passIndices);
    EXPECT_EQ(diagnostics.plannedQueueBatches[1].prerequisiteSyncIndices,
              plan.queueBatches[1].prerequisiteSyncIndices);
    EXPECT_EQ(diagnostics.plannedQueueSyncs[0].sourceBatchIndex, plan.queueSyncs[0].sourceBatchIndex);
    EXPECT_EQ(diagnostics.plannedQueueSyncs[0].targetBatchIndex, plan.queueSyncs[0].targetBatchIndex);
}





TEST(RenderGraphValidation, SubmissionPlanSharesOneSyncAcrossTwoPassPairsInTheSameBatches)
{
    FakeDevice device;
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsAsyncCompute = true;
    capabilities.supportsDefaultQueueFenceSignal = true;
    capabilities.supportsQueueSubmissionPlan = true;
    capabilities.queueTopology.logicalQueueDomains = {
        GPUQueueDomain::Graphics, GPUQueueDomain::Compute, GPUQueueDomain::Copy};
    capabilities.queueTopology.activeDomainCount = 3;
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(
        graph, RenderGraph::QueueExecutionMode::MultiQueue));

    RHIBufferDesc desc;
    desc.size = 1024;
    desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
    FakeBuffer first(desc);
    FakeBuffer second(desc);
    struct Data { RGBufferHandle buffer; };
    const auto addBranch = [&](FakeBuffer& buffer, const char* producer, const char* consumer)
    {
        const RGBufferHandle resource = RenderGraphValidationAccess::ImportBuffer(
            graph, &buffer, RHIResourceState::Common);
        graph.AddPass<Data>(
            producer, RenderGraphPassType::Graphics,
            [resource](RenderGraphBuilder& builder, Data& data)
            {
                data.buffer = builder.Write(resource, RHIResourceState::UnorderedAccess);
            },
            [](const Data&, RHICommandContext&) {});
        graph.AddPass<Data>(
            consumer, RenderGraphPassType::Compute,
            [resource](RenderGraphBuilder& builder, Data& data)
            {
                data.buffer = builder.ReadWrite(resource);
            },
            [](const Data&, RHICommandContext&) {});
        graph.SetExportState(resource, RHIResourceState::ShaderResource);
    };
    addBranch(first, "ProduceA", "ConsumeA");
    addBranch(second, "ProduceB", "ConsumeB");
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    const auto plan = graph.GetSubmissionPlan();
    ASSERT_EQ(plan.queueBatches.size(), 3u);
    EXPECT_EQ(plan.queueBatches[0].passIndices, std::vector<uint32>({0u, 2u}));
    EXPECT_EQ(plan.queueBatches[1].passIndices, std::vector<uint32>({1u, 3u}));
    EXPECT_EQ(plan.queueBatches[1].prerequisiteBatchIndices, std::vector<uint32>({0u}));
    EXPECT_EQ(plan.queueBatches[1].prerequisiteSyncIndices, std::vector<uint32>({0u}));
    EXPECT_EQ(plan.crossQueueSyncCount, 1u);
    ASSERT_EQ(plan.queueSyncs.size(), 2u);
    const auto& dependency = plan.queueSyncs[0];
    EXPECT_EQ(dependency.reason, RenderGraph::DiagnosticSyncReason::CrossQueueDependency);
    EXPECT_EQ(dependency.sourceBatchIndex, 0u);
    EXPECT_EQ(dependency.targetBatchIndex, 1u);
    EXPECT_EQ(dependency.sourcePassIndex, 0u);
    EXPECT_EQ(dependency.targetPassIndex, 1u);

    EXPECT_EQ(plan.terminalGraphicsBatchIndex, 2u);
    EXPECT_TRUE(plan.queueBatches[2].syntheticTerminal);
    EXPECT_EQ(plan.queueBatches[2].prerequisiteBatchIndices, std::vector<uint32>({1u}));
    EXPECT_EQ(plan.queueBatches[2].prerequisiteSyncIndices, std::vector<uint32>({1u}));
    EXPECT_EQ(plan.queueSyncs[1].reason, RenderGraph::DiagnosticSyncReason::FinalQueueJoin);
    EXPECT_EQ(plan.queueSyncs[1].sourceBatchIndex, 1u);
    EXPECT_EQ(plan.queueSyncs[1].targetBatchIndex, 2u);
}

TEST(RenderGraphValidation, OwnershipOrdersAllReadersOnBothSidesOfTransfers)
{
    for (const bool texture : {true, false})
    {
        SCOPED_TRACE(texture ? "texture" : "buffer");
        FakeDevice device;
        auto& caps = device.MutableCapabilities();
        caps.supportsAsyncCompute = true;
        caps.supportsDefaultQueueFenceSignal = true;
        caps.supportsQueueSubmissionPlan = true;
        caps.queueTopology.logicalQueueDomains = {
            GPUQueueDomain::Graphics, GPUQueueDomain::Compute, GPUQueueDomain::Copy};
        caps.queueTopology.activeDomainCount = 3;

        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &device);
        ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(
            graph, RenderGraph::QueueExecutionMode::MultiQueue));
        RHIBufferDesc desc;
        desc.size = 256;
        desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource |
                     RHIBufferUsage::UnorderedAccess;
        const auto gate = graph.CreateBuffer(desc);
        graph.AddPass<RGBufferHandle>(
            "DelayFirstReader", RenderGraphPassType::Graphics,
            [gate](RenderGraphBuilder& builder, RGBufferHandle& out)
            {
                out = builder.Write(gate, RHIResourceState::UnorderedAccess);
            },
            [](const RGBufferHandle&, RHICommandContext&) {});

        const auto addReaders = [&](auto input)
        {
            // A later independent reader can reach the ready queue before
            // the declared first reader. None of these access pairs is RAW.
            for (uint32 i = 0; i < 6; ++i)
            {
                const bool compute = i == 2 || i == 3;
                const auto output = graph.CreateBuffer(desc);
                graph.AddPass<RGBufferHandle>(
                    "ReadShared", compute ? RenderGraphPassType::Compute : RenderGraphPassType::Graphics,
                    [=](RenderGraphBuilder& builder, RGBufferHandle& out)
                    {
                        if (i == 0)
                            builder.Read(gate, RHIResourceState::ShaderResource, RHIShaderStage::Pixel);
                        builder.Read(input, RHIResourceState::ShaderResource,
                                     compute ? RHIShaderStage::Compute : RHIShaderStage::Pixel);
                        out = builder.Write(output, RHIResourceState::UnorderedAccess);
                    },
                    [](const RGBufferHandle&, RHICommandContext&) {});
                graph.SetExportState(output, RHIResourceState::ShaderResource);
            }
        };
        const auto importedTexture = device.CreateTexture(
            RHITextureDesc::Texture2D(32, 32, RHIFormat::RGBA16_FLOAT, RHITextureUsage::ShaderResource));
        FakeBuffer importedBuffer(desc);
        if (texture)
            addReaders(RenderGraphValidationAccess::ImportTexture(
                graph, importedTexture.Get(), RHIResourceState::ShaderResource));
        else
            addReaders(RenderGraphValidationAccess::ImportBuffer(
                graph, &importedBuffer, RHIResourceState::ShaderResource));

        RenderGraphValidationAccess::Compile(graph);
        ASSERT_TRUE(graph.GetCompileStats().compileValid);
        const auto plan = graph.GetSubmissionPlan();
        std::array<uint32, 7> batch{};
        batch.fill(RVX_INVALID_INDEX);
        for (const auto& item : plan.queueBatches)
            for (const uint32 pass : item.passIndices)
                batch.at(pass) = item.batchIndex;
        for (auto index : batch)
            ASSERT_LT(index, plan.queueBatches.size());
        const auto ordered = [&](uint32 earlier, uint32 later)
        {
            // Follow actual batch prerequisites, not just execution order.
            std::vector<bool> reached(plan.queueBatches.size());
            reached[batch[earlier]] = true;
            for (const auto& item : plan.queueBatches)
                for (const uint32 before : item.prerequisiteBatchIndices)
                    if (reached.at(before))
                        reached.at(item.batchIndex) = true;
            return bool(reached.at(batch[later]));
        };
        // Independent readers before the first transfer stay independent.
        const auto diagnostics = graph.GetDiagnostics();
        ASSERT_EQ(diagnostics.passes.size(), 7u);
        EXPECT_TRUE(diagnostics.passes[2].dependencies.empty());
        for (const uint32 graphics : {1u, 2u})
            for (const uint32 compute : {3u, 4u})
            {
                ASSERT_NE(plan.queueBatches[batch[graphics]].queue,
                          plan.queueBatches[batch[compute]].queue);
                EXPECT_TRUE(ordered(graphics, compute)) << graphics << " -> " << compute;
                EXPECT_TRUE(ordered(compute, graphics + 4)) << compute << " -> " << graphics + 4;
            }
    }
}

TEST(RenderGraphValidation, MultiQueueRecordsDistinctContextsForGraphicsComputeGraphics)
{
    FakeDevice device;
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsAsyncCompute = true;
    capabilities.supportsDefaultQueueFenceSignal = true;
    capabilities.supportsQueueSubmissionPlan = true;
    capabilities.queueTopology.logicalQueueDomains = {
        GPUQueueDomain::Graphics,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Copy};
    capabilities.queueTopology.activeDomainCount = 3;

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(graph,
        RenderGraph::QueueExecutionMode::MultiQueue));
    RHIBufferDesc desc;
    desc.size = 1024;
    desc.usage = RHIBufferUsage::Structured |
                 RHIBufferUsage::UnorderedAccess;
    FakeBuffer buffer(desc);
    const RGBufferHandle resource = RenderGraphValidationAccess::ImportBuffer(graph,
        &buffer, RHIResourceState::Common);
    struct Data { RGBufferHandle buffer; };
    graph.AddPass<Data>(
        "QueuePlanGraphicsProduce",
        RenderGraphPassType::Graphics,
        [resource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.Write(
                resource, RHIResourceState::UnorderedAccess);
        },
        [](const Data&, RHICommandContext&) {});
    graph.AddPass<Data>(
        "QueuePlanComputeTransform",
        RenderGraphPassType::Compute,
        [resource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.ReadWrite(resource);
        },
        [](const Data&, RHICommandContext&) {});
    graph.AddPass<Data>(
        "QueuePlanGraphicsConsume",
        RenderGraphPassType::Graphics,
        [resource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.ReadWrite(resource);
        },
        [](const Data&, RHICommandContext&) {});
    graph.SetExportState(resource, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    RenderGraph::RecordedQueueSubmission recorded;
    ASSERT_TRUE(RenderGraphValidationAccess::RecordQueueSubmission(graph, recorded));
    ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(recorded.plan));
    ASSERT_EQ(recorded.plan.batches.size(), 4u);
    ASSERT_EQ(recorded.ownedContexts.size(), 4u);
    EXPECT_EQ(recorded.plan.terminalGraphicsBatchIndex, 3u);
    EXPECT_EQ(recorded.plan.batches[0].queueType,
              RHICommandQueueType::Graphics);
    EXPECT_EQ(recorded.plan.batches[1].queueType,
              RHICommandQueueType::Compute);
    EXPECT_EQ(recorded.plan.batches[2].queueType,
              RHICommandQueueType::Graphics);
    EXPECT_EQ(recorded.plan.batches[3].queueType,
              RHICommandQueueType::Graphics);
    EXPECT_NE(recorded.ownedContexts[0].Get(),
              recorded.ownedContexts[2].Get());

    const auto hasOwnership = [](const FakeCommandContext& context,
                                 GPUQueueDomain before,
                                 GPUQueueDomain after)
    {
        return std::any_of(
            context.bufferBarriers.begin(),
            context.bufferBarriers.end(),
            [before, after](const RHIBufferBarrier& barrier)
            {
                return barrier.hasScopedAccess &&
                       barrier.accessBefore.domain == before &&
                       barrier.accessAfter.domain == after &&
                       HasDependencyKind(
                           barrier.dependencyKind,
                           RHIDependencyKind::Ownership);
            });
    };
    const auto& graphicsProduce = *static_cast<FakeCommandContext*>(
        recorded.ownedContexts[0].Get());
    const auto& computeTransform = *static_cast<FakeCommandContext*>(
        recorded.ownedContexts[1].Get());
    const auto& graphicsConsume = *static_cast<FakeCommandContext*>(
        recorded.ownedContexts[2].Get());
    EXPECT_TRUE(hasOwnership(graphicsProduce,
                             GPUQueueDomain::Graphics,
                             GPUQueueDomain::Compute));
    EXPECT_TRUE(hasOwnership(computeTransform,
                             GPUQueueDomain::Graphics,
                             GPUQueueDomain::Compute));
    EXPECT_TRUE(hasOwnership(computeTransform,
                             GPUQueueDomain::Compute,
                             GPUQueueDomain::Graphics));
    EXPECT_TRUE(hasOwnership(graphicsConsume,
                             GPUQueueDomain::Compute,
                             GPUQueueDomain::Graphics));
}

TEST(RenderGraphValidation,
     MultiQueueKeepsPinnedComputeOnGraphicsAndSynchronizesAsyncCompute)
{
    FakeDevice device;
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsAsyncCompute = true;
    capabilities.supportsDefaultQueueFenceSignal = true;
    capabilities.supportsQueueSubmissionPlan = true;
    capabilities.queueTopology.logicalQueueDomains = {
        GPUQueueDomain::Graphics,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Copy};
    capabilities.queueTopology.activeDomainCount = 3;

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(
        graph, RenderGraph::QueueExecutionMode::MultiQueue));

    RHIBufferDesc desc;
    desc.size = 1024;
    desc.usage = RHIBufferUsage::Structured |
                 RHIBufferUsage::UnorderedAccess;
    FakeBuffer pinnedBuffer(desc);
    FakeBuffer asyncBuffer(desc);
    const RGBufferHandle pinned = RenderGraphValidationAccess::ImportBuffer(
        graph, &pinnedBuffer, RHIResourceState::Common);
    const RGBufferHandle async = RenderGraphValidationAccess::ImportBuffer(
        graph, &asyncBuffer, RHIResourceState::Common);

    struct Data
    {
        RGBufferHandle first{};
        RGBufferHandle second{};
    };

    graph.AddPass<Data>(
        "PinnedComputeWritesPersistentState",
        RenderGraphPassType::Compute,
        RenderGraphQueueAffinity::Graphics,
        [pinned](RenderGraphBuilder& builder, Data& data)
        {
            data.first = builder.Write(
                pinned, RHIResourceState::UnorderedAccess);
        },
        [](const Data&, RHICommandContext&) {});
    graph.AddPass<Data>(
        "AsyncComputeWritesIndependentState",
        RenderGraphPassType::Compute,
        [async](RenderGraphBuilder& builder, Data& data)
        {
            data.first = builder.Write(
                async, RHIResourceState::UnorderedAccess);
        },
        [](const Data&, RHICommandContext&) {});
    graph.AddPass<Data>(
        "GraphicsConsumesPinnedAndAsyncState",
        RenderGraphPassType::Graphics,
        [pinned, async](RenderGraphBuilder& builder, Data& data)
        {
            data.first = builder.ReadWrite(pinned);
            data.second = builder.ReadWrite(async);
        },
        [](const Data&, RHICommandContext&) {});
    graph.SetExportState(pinned, RHIResourceState::ShaderResource);
    graph.SetExportState(async, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    const RenderGraph::Diagnostics diagnostics = graph.GetDiagnostics();
    ASSERT_EQ(diagnostics.passes.size(), 3u);
    EXPECT_EQ(diagnostics.passes[0].type, RenderGraphPassType::Compute);
    EXPECT_EQ(diagnostics.passes[0].queueAffinity,
              RenderGraphQueueAffinity::Graphics);
    EXPECT_EQ(diagnostics.passes[0].plannedExecutionQueue,
              RenderGraph::DiagnosticExecutionQueue::Graphics);
    EXPECT_EQ(diagnostics.passes[1].queueAffinity,
              RenderGraphQueueAffinity::Default);
    EXPECT_EQ(diagnostics.passes[1].plannedExecutionQueue,
              RenderGraph::DiagnosticExecutionQueue::Compute);
    EXPECT_TRUE(std::any_of(
        diagnostics.plannedQueueSyncs.begin(),
        diagnostics.plannedQueueSyncs.end(),
        [](const RenderGraph::PlannedQueueSyncDiagnostic& sync)
        {
            return sync.sourceQueue ==
                       RenderGraph::DiagnosticExecutionQueue::Compute &&
                   sync.targetQueue ==
                       RenderGraph::DiagnosticExecutionQueue::Graphics &&
                   sync.reason ==
                       RenderGraph::DiagnosticSyncReason::CrossQueueDependency;
        }));

    RenderGraph::RecordedQueueSubmission recorded;
    ASSERT_TRUE(RenderGraphValidationAccess::RecordQueueSubmission(graph, recorded));
    ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(recorded.plan));
    // The imported async buffer first needs an explicit Graphics release to
    // the Compute queue, followed by the pinned Graphics, regular Compute,
    // consuming Graphics, and terminal Graphics batches.
    ASSERT_EQ(recorded.plan.batches.size(), 5u);
    EXPECT_EQ(recorded.plan.batches[0].queueType,
              RHICommandQueueType::Graphics);
    EXPECT_EQ(recorded.plan.batches[1].queueType,
              RHICommandQueueType::Graphics);
    EXPECT_EQ(recorded.plan.batches[2].queueType,
              RHICommandQueueType::Compute);
    EXPECT_EQ(recorded.plan.batches[3].queueType,
              RHICommandQueueType::Graphics);
    EXPECT_EQ(recorded.plan.batches[4].queueType,
              RHICommandQueueType::Graphics);
}

TEST(RenderGraphValidation, QueueAffinityIsPlanHashInputAndRejectsIllegalPairs)
{
    RHIBufferDesc desc;
    desc.size = 1024;
    desc.usage = RHIBufferUsage::Structured |
                 RHIBufferUsage::UnorderedAccess;

    FakeBuffer defaultBuffer(desc);
    RenderGraph defaultGraph;
    const RGBufferHandle defaultHandle =
        RenderGraphValidationAccess::ImportBuffer(
            defaultGraph, &defaultBuffer, RHIResourceState::Common);
    struct Data
    {
        RGBufferHandle buffer{};
    };
    defaultGraph.AddPass<Data>(
        "ComputeAffinityHashInput",
        RenderGraphPassType::Compute,
        [defaultHandle](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.Write(
                defaultHandle, RHIResourceState::UnorderedAccess);
        },
        [](const Data&, RHICommandContext&) {});
    defaultGraph.SetExportState(defaultHandle, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(defaultGraph);
    ASSERT_TRUE(defaultGraph.GetCompileStats().compileValid);

    FakeBuffer graphicsBuffer(desc);
    RenderGraph graphicsGraph;
    const RGBufferHandle graphicsHandle =
        RenderGraphValidationAccess::ImportBuffer(
            graphicsGraph, &graphicsBuffer, RHIResourceState::Common);
    graphicsGraph.AddPass<Data>(
        "ComputeAffinityHashInput",
        RenderGraphPassType::Compute,
        RenderGraphQueueAffinity::Graphics,
        [graphicsHandle](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.Write(
                graphicsHandle, RHIResourceState::UnorderedAccess);
        },
        [](const Data&, RHICommandContext&) {});
    graphicsGraph.SetExportState(graphicsHandle, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graphicsGraph);
    ASSERT_TRUE(graphicsGraph.GetCompileStats().compileValid);

    const RenderGraph::Diagnostics defaultDiagnostics = defaultGraph.GetDiagnostics();
    const RenderGraph::Diagnostics graphicsDiagnostics = graphicsGraph.GetDiagnostics();
    ASSERT_EQ(defaultDiagnostics.passes.size(), 1u);
    ASSERT_EQ(graphicsDiagnostics.passes.size(), 1u);
    EXPECT_EQ(defaultDiagnostics.passes[0].queueAffinity,
              RenderGraphQueueAffinity::Default);
    EXPECT_EQ(graphicsDiagnostics.passes[0].queueAffinity,
              RenderGraphQueueAffinity::Graphics);
    EXPECT_EQ(defaultDiagnostics.passes[0].plannedExecutionQueue,
              graphicsDiagnostics.passes[0].plannedExecutionQueue);
    EXPECT_NE(defaultGraph.GetCompileStats().planHash,
              graphicsGraph.GetCompileStats().planHash);

    FakeBuffer invalidBuffer(desc);
    RenderGraph invalidGraph;
    const RGBufferHandle invalidHandle =
        RenderGraphValidationAccess::ImportBuffer(
            invalidGraph, &invalidBuffer, RHIResourceState::Common);
    invalidGraph.AddPass<Data>(
        "InvalidComputeCopyAffinity",
        RenderGraphPassType::Compute,
        RenderGraphQueueAffinity::Copy,
        [invalidHandle](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.Write(
                invalidHandle, RHIResourceState::UnorderedAccess);
        },
        [](const Data&, RHICommandContext&) {});
    invalidGraph.SetExportState(invalidHandle, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(invalidGraph);
    EXPECT_FALSE(invalidGraph.GetCompileStats().compileValid);
    EXPECT_EQ(invalidGraph.GetCompileStats().validationErrorCount, 1u);
    ASSERT_EQ(invalidGraph.GetCompileDiagnostics().size(), 1u);
    EXPECT_NE(invalidGraph.GetCompileDiagnostics()[0].find("incompatible"),
              std::string::npos);
}

TEST(RenderGraphValidation,
     ParallelRecordingRunsIndependentDependencyLevelBatchesConcurrently)
{
    ScopedJobSystem jobs(2);
    FakeDevice device;
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsAsyncCompute = true;
    capabilities.supportsDefaultQueueFenceSignal = true;
    capabilities.supportsQueueSubmissionPlan = true;
    capabilities.queueTopology.logicalQueueDomains = {
        GPUQueueDomain::Graphics,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Copy};
    capabilities.queueTopology.activeDomainCount = 3;

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(graph,
        RenderGraph::QueueExecutionMode::MultiQueue));
    RenderGraphValidationAccess::SetParallelRecordingEnabled(graph, true);
    ASSERT_TRUE(graph.IsParallelRecordingEnabled());

    RHIBufferDesc desc;
    desc.size = 256;
    desc.usage = RHIBufferUsage::Structured |
                 RHIBufferUsage::UnorderedAccess;
    FakeBuffer graphicsBuffer(desc);
    FakeBuffer computeBuffer(desc);
    const RGBufferHandle graphicsResource = RenderGraphValidationAccess::ImportBuffer(graph,
        &graphicsBuffer, RHIResourceState::Common);
    const RGBufferHandle computeResource = RenderGraphValidationAccess::ImportBuffer(graph,
        &computeBuffer, RHIResourceState::Common);

    std::mutex rendezvousMutex;
    std::condition_variable rendezvousCv;
    uint32 arrived = 0;
    std::atomic<uint32> successfulRendezvous = 0;
    const auto rendezvous = [&]()
    {
        std::unique_lock lock(rendezvousMutex);
        ++arrived;
        rendezvousCv.notify_all();
        if (rendezvousCv.wait_for(
                lock,
                std::chrono::seconds(2),
                [&arrived]() { return arrived == 2U; }))
        {
            successfulRendezvous.fetch_add(1, std::memory_order_relaxed);
        }
    };

    struct Data
    {
        RGBufferHandle buffer;
    };
    graph.AddPass<Data>(
        "ParallelGraphics",
        RenderGraphPassType::Graphics,
        [graphicsResource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.Write(
                graphicsResource, RHIResourceState::UnorderedAccess);
        },
        [&rendezvous](const Data&, RHICommandContext&) { rendezvous(); });
    graph.AddPass<Data>(
        "ParallelCompute",
        RenderGraphPassType::Compute,
        [computeResource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.Write(
                computeResource, RHIResourceState::UnorderedAccess);
        },
        [&rendezvous](const Data&, RHICommandContext&) { rendezvous(); });
    graph.SetExportState(graphicsResource, RHIResourceState::ShaderResource);
    graph.SetExportState(computeResource, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    const RenderGraph::SubmissionPlan plan = graph.GetSubmissionPlan();
    ASSERT_GE(plan.queueBatches.size(), 3U);
    ASSERT_GE(plan.asyncOverlapCandidateLevelCount, 1U);

    RenderGraph::RecordedQueueSubmission recorded;
    ASSERT_TRUE(RenderGraphValidationAccess::RecordQueueSubmission(graph, recorded));
    EXPECT_EQ(successfulRendezvous.load(std::memory_order_relaxed), 2U);
    const RenderGraph::CompileStats& stats = graph.GetCompileStats();
    EXPECT_TRUE(stats.parallelRecordingEnabled);
    EXPECT_TRUE(stats.parallelRecordingUsed);
    EXPECT_EQ(stats.lastParallelRecordingLevelCount, 1U);
    EXPECT_EQ(stats.lastParallelRecordingBatchCount, 2U);
    EXPECT_EQ(stats.lastExecutedPassCount, 2U);

    const RenderGraph::Diagnostics diagnostics = graph.GetDiagnostics();
    ASSERT_EQ(diagnostics.passes.size(), 2U);
    EXPECT_EQ(diagnostics.passes[0].executionSerial, 0U);
    EXPECT_EQ(diagnostics.passes[1].executionSerial, 1U);
    const std::string json = graph.ExportDiagnosticsJson();
    EXPECT_NE(json.find("\"parallelRecordingUsed\": true"),
              std::string::npos);
}

TEST(RenderGraphValidation, MultiQueuePlansCopyComputeGraphicsAndTerminalJoin)
{
    FakeDevice device;
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsAsyncCompute = true;
    capabilities.supportsDefaultQueueFenceSignal = true;
    capabilities.supportsQueueSubmissionPlan = true;
    capabilities.queueTopology.logicalQueueDomains = {
        GPUQueueDomain::Graphics,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Copy};
    capabilities.queueTopology.activeDomainCount = 3;
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(graph,
        RenderGraph::QueueExecutionMode::MultiQueue));
    RHIBufferDesc desc;
    desc.size = 2048;
    desc.usage = RHIBufferUsage::CopyDst |
                 RHIBufferUsage::Structured |
                 RHIBufferUsage::UnorderedAccess;
    FakeBuffer buffer(desc);
    const RGBufferHandle resource = RenderGraphValidationAccess::ImportBuffer(graph,
        &buffer, RHIResourceState::Common);
    struct Data { RGBufferHandle buffer; };
    graph.AddPass<Data>(
        "QueuePlanCopy",
        RenderGraphPassType::Copy,
        [resource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.Write(resource, RHIResourceState::CopyDest);
        },
        [](const Data&, RHICommandContext&) {});
    graph.AddPass<Data>(
        "QueuePlanCompute",
        RenderGraphPassType::Compute,
        [resource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.ReadWrite(resource);
        },
        [](const Data&, RHICommandContext&) {});
    graph.AddPass<Data>(
        "QueuePlanGraphics",
        RenderGraphPassType::Graphics,
        [resource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.ReadWrite(resource);
        },
        [](const Data&, RHICommandContext&) {});
    graph.SetExportState(resource, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    const RenderGraph::SubmissionPlan plan = graph.GetSubmissionPlan();
    ASSERT_EQ(plan.queueBatches.size(), 5u);
    EXPECT_EQ(plan.copyBatchCount, 1u);
    EXPECT_EQ(plan.computeBatchCount, 1u);
    EXPECT_EQ(plan.queueBatches[0].queue,
              RenderGraph::DiagnosticExecutionQueue::Graphics);
    EXPECT_TRUE(plan.queueBatches[0].syntheticInitialRelease);
    EXPECT_EQ(plan.queueBatches[1].queue,
              RenderGraph::DiagnosticExecutionQueue::Copy);
    EXPECT_EQ(plan.queueBatches[2].queue,
              RenderGraph::DiagnosticExecutionQueue::Compute);
    EXPECT_EQ(plan.queueBatches[3].queue,
              RenderGraph::DiagnosticExecutionQueue::Graphics);
    EXPECT_TRUE(plan.queueBatches[4].syntheticTerminal);
    EXPECT_EQ(plan.queueBatches[1].prerequisiteBatchIndices,
              std::vector<uint32>({0u}));
    EXPECT_EQ(plan.queueBatches[2].prerequisiteBatchIndices,
              std::vector<uint32>({1u}));

    RenderGraph::RecordedQueueSubmission recorded;
    ASSERT_TRUE(RenderGraphValidationAccess::RecordQueueSubmission(graph, recorded));
    EXPECT_TRUE(ValidateRHIQueueSubmissionPlan(recorded.plan));
    ASSERT_EQ(recorded.ownedContexts.size(), 5u);
    const auto& initialRelease = *static_cast<FakeCommandContext*>(
        recorded.ownedContexts[0].Get());
    ASSERT_FALSE(initialRelease.bufferBarriers.empty());
    EXPECT_TRUE(std::any_of(
        initialRelease.bufferBarriers.begin(),
        initialRelease.bufferBarriers.end(),
        [](const RHIBufferBarrier& barrier)
        {
            return barrier.hasScopedAccess &&
                   barrier.accessBefore.domain == GPUQueueDomain::Graphics &&
                   barrier.accessAfter.domain == GPUQueueDomain::Copy &&
                   HasDependencyKind(barrier.dependencyKind,
                                     RHIDependencyKind::Ownership);
        }));
}

TEST(RenderGraphValidation,
     MultiQueueExportReleasesUntouchedExternalRangesToTerminal)
{
    FakeDevice device;
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsAsyncCompute = true;
    capabilities.supportsDefaultQueueFenceSignal = true;
    capabilities.supportsQueueSubmissionPlan = true;
    capabilities.queueTopology.logicalQueueDomains = {
        GPUQueueDomain::Graphics,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Copy};
    capabilities.queueTopology.activeDomainCount = 3;

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(graph,
        RenderGraph::QueueExecutionMode::MultiQueue));

    constexpr uint64 bufferSize = 384;
    constexpr uint64 dirtyOffset = 96;
    constexpr uint64 dirtySize = 192;
    RHIBufferDesc desc;
    desc.size = bufferSize;
    desc.usage = RHIBufferUsage::CopyDst |
                 RHIBufferUsage::Structured;
    FakeBuffer buffer(desc);
    const RGBufferHandle resource = RenderGraphValidationAccess::ImportBuffer(graph,
        &buffer,
        MakeRHIBufferAccessSnapshot(
            RHIResourceState::ShaderResource,
            RHIShaderStage::Compute,
            GPUQueueDomain::Compute,
            RHIContentValidity::Valid));

    struct Data
    {
        RGBufferHandle buffer;
    };
    graph.AddPass<Data>(
        "PartialCopyUpdate",
        RenderGraphPassType::Copy,
        [resource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.Write(
                resource.Range(dirtyOffset, dirtySize),
                RHIResourceState::CopyDest);
        },
        [](const Data&, RHICommandContext&) {});
    graph.SetExportAccess(
        resource,
        MakeRHIAccessSnapshot(
            RHIResourceState::ShaderResource,
            RHIShaderStage::AllGraphics,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Valid));
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    const RenderGraph::SubmissionPlan plan = graph.GetSubmissionPlan();
    const auto initialRelease = std::find_if(
        plan.queueBatches.begin(),
        plan.queueBatches.end(),
        [](const RenderGraph::PlannedQueueBatchDiagnostic& batch)
        {
            return batch.syntheticInitialRelease &&
                   batch.queue ==
                       RenderGraph::DiagnosticExecutionQueue::Compute;
        });
    ASSERT_NE(initialRelease, plan.queueBatches.end());
    ASSERT_NE(plan.terminalGraphicsBatchIndex, RVX_INVALID_INDEX);
    ASSERT_LT(plan.terminalGraphicsBatchIndex, plan.queueBatches.size());
    const auto& terminal =
        plan.queueBatches[plan.terminalGraphicsBatchIndex];
    EXPECT_NE(std::find(terminal.prerequisiteBatchIndices.begin(),
                        terminal.prerequisiteBatchIndices.end(),
                        initialRelease->batchIndex),
              terminal.prerequisiteBatchIndices.end());

    RenderGraph::RecordedQueueSubmission recorded;
    ASSERT_TRUE(RenderGraphValidationAccess::RecordQueueSubmission(graph, recorded));
    ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(recorded.plan));
    ASSERT_EQ(recorded.ownedContexts.size(), plan.queueBatches.size());

    const auto& releaseContext = *static_cast<FakeCommandContext*>(
        recorded.ownedContexts[initialRelease->batchIndex].Get());
    const auto& terminalContext = *static_cast<FakeCommandContext*>(
        recorded.ownedContexts[plan.terminalGraphicsBatchIndex].Get());
    const auto hasOwnershipRange = [](
        const FakeCommandContext& context,
        GPUQueueDomain before,
        GPUQueueDomain after,
        uint64 offset,
        uint64 size)
    {
        return std::any_of(
            context.bufferBarriers.begin(),
            context.bufferBarriers.end(),
            [before, after, offset, size](const RHIBufferBarrier& barrier)
            {
                return barrier.hasScopedAccess &&
                       barrier.accessBefore.domain == before &&
                       barrier.accessAfter.domain == after &&
                       barrier.offset == offset &&
                       barrier.size == size &&
                       HasDependencyKind(
                           barrier.dependencyKind,
                           RHIDependencyKind::Ownership);
            });
    };

    EXPECT_TRUE(hasOwnershipRange(
        releaseContext,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Copy,
        dirtyOffset,
        dirtySize));
    EXPECT_TRUE(hasOwnershipRange(
        releaseContext,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Graphics,
        0,
        dirtyOffset));
    EXPECT_TRUE(hasOwnershipRange(
        releaseContext,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Graphics,
        dirtyOffset + dirtySize,
        bufferSize - dirtyOffset - dirtySize));
    EXPECT_TRUE(hasOwnershipRange(
        terminalContext,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Graphics,
        0,
        dirtyOffset));
    EXPECT_TRUE(hasOwnershipRange(
        terminalContext,
        GPUQueueDomain::Copy,
        GPUQueueDomain::Graphics,
        dirtyOffset,
        dirtySize));
    EXPECT_TRUE(hasOwnershipRange(
        terminalContext,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Graphics,
        dirtyOffset + dirtySize,
        bufferSize - dirtyOffset - dirtySize));
}

TEST(RenderGraphValidation,
     BufferRangesCollapseToOnePhysicalStateWhenTheRhiCannotTrackThem)
{
    FakeDevice device;
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsBufferRangeBarriers = false;
    capabilities.supportsAsyncCompute = true;
    capabilities.supportsDefaultQueueFenceSignal = true;
    capabilities.supportsQueueSubmissionPlan = true;
    capabilities.queueTopology.logicalQueueDomains = {
        GPUQueueDomain::Graphics,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Copy};
    capabilities.queueTopology.activeDomainCount = 3;

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(
        graph, RenderGraph::QueueExecutionMode::MultiQueue));

    constexpr uint64 bufferSize = 384;
    constexpr uint64 dirtyOffset = 96;
    constexpr uint64 dirtySize = 192;
    RHIBufferDesc desc;
    desc.size = bufferSize;
    desc.usage = RHIBufferUsage::CopyDst |
                 RHIBufferUsage::Structured;
    FakeBuffer buffer(desc);
    const RGBufferHandle resource =
        RenderGraphValidationAccess::ImportBuffer(
            graph,
            &buffer,
            MakeRHIBufferAccessSnapshot(
                RHIResourceState::ShaderResource,
                RHIShaderStage::Compute,
                GPUQueueDomain::Compute,
                RHIContentValidity::Valid));

    struct Data
    {
        RGBufferHandle buffer;
    };
    graph.AddPass<Data>(
        "PartialCopyUpdateWithoutRangeBarriers",
        RenderGraphPassType::Copy,
        [resource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.Write(
                resource.Range(dirtyOffset, dirtySize),
                RHIResourceState::CopyDest);
        },
        [](const Data&, RHICommandContext&) {});
    graph.SetExportAccess(
        resource,
        MakeRHIAccessSnapshot(
            RHIResourceState::ShaderResource,
            RHIShaderStage::AllGraphics,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Valid));
    RenderGraphValidationAccess::Compile(graph);

    const RenderGraph::CompileStats& stats = graph.GetCompileStats();
    ASSERT_TRUE(stats.compileValid);
    EXPECT_FALSE(stats.bufferRangeBarriersSupported);
    EXPECT_EQ(stats.bufferRangeBarrierCollapseCount, 1u);

    const RenderGraph::SubmissionPlan plan = graph.GetSubmissionPlan();
    ASSERT_NE(plan.terminalGraphicsBatchIndex, RVX_INVALID_INDEX);
    ASSERT_LT(plan.terminalGraphicsBatchIndex, plan.queueBatches.size());

    RenderGraph::RecordedQueueSubmission recorded;
    ASSERT_TRUE(RenderGraphValidationAccess::RecordQueueSubmission(
        graph, recorded));
    ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(recorded.plan));
    ASSERT_EQ(recorded.ownedContexts.size(), plan.queueBatches.size());

    uint32 terminalCopyToGraphicsAcquireCount = 0;
    for (uint32 contextIndex = 0;
         contextIndex < recorded.ownedContexts.size();
         ++contextIndex)
    {
        const auto& context = *static_cast<FakeCommandContext*>(
            recorded.ownedContexts[contextIndex].Get());
        for (const RHIBufferBarrier& barrier : context.bufferBarriers)
        {
            EXPECT_EQ(barrier.offset, 0u);
            EXPECT_EQ(barrier.size, RVX_WHOLE_SIZE);
            if (contextIndex == plan.terminalGraphicsBatchIndex &&
                barrier.hasScopedAccess &&
                barrier.accessBefore.domain == GPUQueueDomain::Copy &&
                barrier.accessAfter.domain == GPUQueueDomain::Graphics &&
                HasDependencyKind(
                    barrier.dependencyKind,
                    RHIDependencyKind::Ownership))
            {
                ++terminalCopyToGraphicsAcquireCount;
            }
        }
    }
    EXPECT_EQ(terminalCopyToGraphicsAcquireCount, 1u);

    const RHIBufferAccessSnapshot finalAccess =
        graph.GetRealizedAccess(resource);
    EXPECT_EQ(finalAccess.uniformAccess.domain,
              GPUQueueDomain::Graphics);
    EXPECT_EQ(finalAccess.uniformAccess.layout,
              RHIResourceLayout::ShaderReadOnly);
    EXPECT_TRUE(finalAccess.rangeOverrides.empty());
}

TEST(RenderGraphValidation,
     NonUniformInitialBufferAccessFailsWithoutRangeBarrierSupport)
{
    FakeDevice device;
    device.MutableCapabilities().supportsBufferRangeBarriers = false;

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);

    RHIBufferDesc desc;
    desc.size = 384;
    desc.usage = RHIBufferUsage::Structured;
    FakeBuffer buffer(desc);
    RHIBufferAccessSnapshot initialAccess =
        MakeRHIBufferAccessSnapshot(
            RHIResourceState::ShaderResource,
            RHIShaderStage::Compute,
            GPUQueueDomain::Compute,
            RHIContentValidity::Valid);
    initialAccess.rangeOverrides.push_back({
        96,
        192,
        MakeRHIAccessSnapshot(
            RHIResourceState::CopyDest,
            RHIShaderStage::None,
            GPUQueueDomain::Copy,
            RHIContentValidity::Valid)});
    RenderGraphValidationAccess::ImportBuffer(
        graph, &buffer, initialAccess);

    RenderGraphValidationAccess::Compile(graph);
    EXPECT_FALSE(graph.GetCompileStats().compileValid);
    EXPECT_GT(graph.GetCompileStats().validationErrorCount, 0u);
    const auto& diagnostics = graph.GetCompileDiagnostics();
    EXPECT_TRUE(std::any_of(
        diagnostics.begin(),
        diagnostics.end(),
        [](const std::string& diagnostic)
        {
            return diagnostic.find(
                       "does not support buffer range barriers") !=
                   std::string::npos;
        }));
}

TEST(RenderGraphValidation,
     ConflictingPassBufferRangesFailWithoutRangeBarrierSupport)
{
    FakeDevice device;
    device.MutableCapabilities().supportsBufferRangeBarriers = false;

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);

    RHIBufferDesc desc;
    desc.size = 384;
    desc.usage = RHIBufferUsage::CopySrc | RHIBufferUsage::CopyDst;
    FakeBuffer buffer(desc);
    const RGBufferHandle resource =
        RenderGraphValidationAccess::ImportBuffer(
            graph,
            &buffer,
            MakeRHIBufferAccessSnapshot(
                RHIResourceState::Common,
                RHIShaderStage::None,
                GPUQueueDomain::Graphics,
                RHIContentValidity::Valid));

    struct Data
    {
        RGBufferHandle source;
        RGBufferHandle destination;
    };
    graph.AddPass<Data>(
        "InPlaceRangeCopy",
        RenderGraphPassType::Copy,
        [resource](RenderGraphBuilder& builder, Data& data)
        {
            data.source = builder.Read(
                resource.Range(0, 192),
                RHIResourceState::CopySource);
            data.destination = builder.Write(
                resource.Range(192, 192),
                RHIResourceState::CopyDest);
        },
        [](const Data&, RHICommandContext&) {});

    RenderGraphValidationAccess::Compile(graph);
    EXPECT_FALSE(graph.GetCompileStats().compileValid);
    EXPECT_GT(graph.GetCompileStats().validationErrorCount, 0u);
    const auto& diagnostics = graph.GetCompileDiagnostics();
    EXPECT_TRUE(std::any_of(
        diagnostics.begin(),
        diagnostics.end(),
        [](const std::string& diagnostic)
        {
            return diagnostic.find(
                       "supports only whole-resource buffer barriers") !=
                   std::string::npos;
        }));
}

TEST(RenderGraphValidation, MultiQueueTerminalJoinsIndependentBranchesAndFoldsAliases)
{
    FakeDevice device;
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsAsyncCompute = true;
    capabilities.supportsDefaultQueueFenceSignal = true;
    capabilities.supportsQueueSubmissionPlan = true;
    capabilities.queueTopology.logicalQueueDomains = {
        GPUQueueDomain::Graphics,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Graphics};
    capabilities.queueTopology.activeDomainCount = 2;
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(graph,
        RenderGraph::QueueExecutionMode::MultiQueue));
    RHIBufferDesc desc;
    desc.size = 512;
    desc.usage = RHIBufferUsage::Structured |
                 RHIBufferUsage::UnorderedAccess;
    FakeBuffer graphicsBuffer(desc);
    FakeBuffer computeBuffer(desc);
    const RGBufferHandle graphicsResource = RenderGraphValidationAccess::ImportBuffer(graph,
        &graphicsBuffer, RHIResourceState::Common);
    const RGBufferHandle computeResource = RenderGraphValidationAccess::ImportBuffer(graph,
        &computeBuffer, RHIResourceState::Common);
    struct Data { RGBufferHandle buffer; };
    graph.AddPass<Data>(
        "IndependentGraphics",
        RenderGraphPassType::Graphics,
        [graphicsResource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.Write(
                graphicsResource, RHIResourceState::UnorderedAccess);
        },
        [](const Data&, RHICommandContext&) {});
    graph.AddPass<Data>(
        "IndependentCompute",
        RenderGraphPassType::Compute,
        [computeResource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.Write(
                computeResource, RHIResourceState::UnorderedAccess);
        },
        [](const Data&, RHICommandContext&) {});
    graph.SetExportState(graphicsResource, RHIResourceState::ShaderResource);
    graph.SetExportState(computeResource, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    RenderGraph::RecordedQueueSubmission recorded;
    ASSERT_TRUE(RenderGraphValidationAccess::RecordQueueSubmission(graph, recorded));
    ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(recorded.plan));
    const auto& terminal = recorded.plan.batches[
        recorded.plan.terminalGraphicsBatchIndex];
    EXPECT_EQ(terminal.prerequisiteBatchIndices.size(), 2u);

    capabilities.queueTopology.logicalQueueDomains[1] =
        GPUQueueDomain::Graphics;
    capabilities.queueTopology.activeDomainCount = 1;
    RenderGraph aliasedGraph;
    RenderGraphValidationAccess::SetDevice(aliasedGraph, &device);
    ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(aliasedGraph,
        RenderGraph::QueueExecutionMode::MultiQueue));
    FakeBuffer aliasedBuffer(desc);
    const RGBufferHandle aliasedResource = RenderGraphValidationAccess::ImportBuffer(aliasedGraph,
        &aliasedBuffer, RHIResourceState::Common);
    aliasedGraph.AddPass<Data>(
        "AliasedCompute",
        RenderGraphPassType::Compute,
        [aliasedResource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.Write(
                aliasedResource, RHIResourceState::UnorderedAccess);
        },
        [](const Data&, RHICommandContext&) {});
    aliasedGraph.SetExportState(
        aliasedResource, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(aliasedGraph);
    const RenderGraph::SubmissionPlan aliasedPlan =
        aliasedGraph.GetSubmissionPlan();
    EXPECT_EQ(aliasedPlan.computeBatchCount, 0u);
    EXPECT_EQ(aliasedPlan.queueSyncCount, 0u);
    EXPECT_TRUE(std::all_of(
        aliasedPlan.queueBatches.begin(),
        aliasedPlan.queueBatches.end(),
        [](const RenderGraph::PlannedQueueBatchDiagnostic& batch)
        {
            return batch.queue ==
                RenderGraph::DiagnosticExecutionQueue::Graphics;
        }));
}

TEST(RenderGraphValidation, FroxelImportsReturnToGraphicsBeforeTheNextGraphicsOnlyFrame)
{
    using Snapshot = RHITextureAccessSnapshot;
    using Handles = std::array<RGTextureHandle, 3>;
    enum class Omit : uint8 { None, ReadHistory, Neutral };
    for (const auto omit : {Omit::None, Omit::ReadHistory, Omit::Neutral})
    {
        SCOPED_TRACE(static_cast<int>(omit));
        FakeDevice device;
        device.EnableTimelineRetirement();
        auto& caps = device.MutableCapabilities();
        caps.supportsQueueSubmissionPlan = true;
        RenderSubmissionTracker tracker;
        ASSERT_TRUE(tracker.Initialize(&device));
        auto historyDesc = RHITextureDesc::Texture2D(8, 4, RHIFormat::RGBA16_FLOAT,
            RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess);
        historyDesc.dimension = RHITextureDimension::Texture3D;
        historyDesc.depth = 4;
        auto shadowDesc = RHITextureDesc::Texture2D(1, 1, RHIFormat::R32_FLOAT,
                                                    RHITextureUsage::ShaderResource);
        shadowDesc.arraySize = 2;
        const std::array<RHITextureRef, 3> textures{
            device.CreateTexture(historyDesc), device.CreateTexture(historyDesc),
            device.CreateTexture(shadowDesc)};
        const auto graphicsRead = MakeRHITextureAccessSnapshot(
            RHIResourceState::ShaderResource, RHIShaderStage::All, GPUQueueDomain::Graphics);
        std::array<Snapshot, 3> access{graphicsRead, graphicsRead, graphicsRead};
        const auto record = [&](RenderGraph& graph, Omit missing)
        {
            RenderGraphValidationAccess::SetDevice(graph, &device);
            // A dropped presentation does not swap the history indices.
            const Handles handles{
                graph.ImportTexture(textures[0], access[0], {"HistoryRead", RGImportedResourceClass::History}),
                graph.ImportTexture(textures[1], access[1], {"HistoryWrite", RGImportedResourceClass::History}),
                graph.ImportTexture(textures[2], access[2], {"NeutralShadow", RGImportedResourceClass::Persistent})};
            const auto injected = graph.CreateTexture(historyDesc);
            struct Data {};
            graph.AddPass<Data>(
                "FroxelVolumetricInjection", RenderGraphPassType::Compute,
                [=](RenderGraphBuilder& builder, Data&)
                {
                    for (const auto input : {handles[0], handles[2]})
                        static_cast<void>(builder.Read(input, RHIResourceState::ShaderResource,
                                                       RHIShaderStage::Compute));
                    static_cast<void>(builder.Write(injected, RHIResourceState::UnorderedAccess));
                },
                [](const Data&, RHICommandContext&) {});
            graph.AddPass<Data>(
                "FroxelVolumetricTemporalResolve", RenderGraphPassType::Compute,
                [=](RenderGraphBuilder& builder, Data&)
                {
                    static_cast<void>(builder.Read(injected, RHIResourceState::ShaderResource,
                                                   RHIShaderStage::Compute));
                    static_cast<void>(builder.Write(handles[1], RHIResourceState::UnorderedAccess));
                    builder.SetExportState(handles[1], RHIResourceState::ShaderResource);
                    if (missing != Omit::ReadHistory)
                        builder.SetExportState(handles[0], RHIResourceState::ShaderResource);
                    if (missing != Omit::Neutral)
                        builder.SetExportState(handles[2], RHIResourceState::ShaderResource);
                },
                [](const Data&, RHICommandContext&) {});
            return handles;
        };

        RenderGraph first;
        const auto handles = record(first, omit);
        RenderGraphCompileOptions options;
        options.queuePolicy = RGQueuePolicy::PreferMultiQueue;
        options.hasCapabilitySnapshot = true;
        options.capabilities = caps;
        RenderGraphCompiler compiler;
        ASSERT_TRUE(compiler.Compile(first, options));
        ASSERT_EQ(first.GetQueueExecutionMode(), RenderGraph::QueueExecutionMode::MultiQueue);
        RenderGraph::RecordedQueueSubmission recorded;
        ASSERT_TRUE(RenderGraphValidationAccess::RecordQueueSubmission(first, recorded));
        ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(recorded.plan));
        const uint32 terminal = recorded.plan.terminalGraphicsBatchIndex;
        ASSERT_LT(terminal, recorded.ownedContexts.size());
        ASSERT_EQ(recorded.plan.batches[terminal].queueType, RHICommandQueueType::Graphics);
        for (size_t i = 0; i < handles.size(); ++i)
        {
            SCOPED_TRACE(i);
            const bool exported = !((i == 0 && omit == Omit::ReadHistory) ||
                                    (i == 2 && omit == Omit::Neutral));
            bool released = false, acquired = false;
            for (size_t batch = 0; batch < recorded.ownedContexts.size(); ++batch)
            {
                const auto* commands = static_cast<FakeCommandContext*>(recorded.ownedContexts[batch].Get());
                for (const auto& barrier : commands->textureBarriers)
                {
                    if (barrier.texture != textures[i].Get() || !barrier.hasScopedAccess ||
                        barrier.accessBefore.domain != GPUQueueDomain::Compute ||
                        barrier.accessAfter.domain != GPUQueueDomain::Graphics ||
                        !HasDependencyKind(barrier.dependencyKind, RHIDependencyKind::Ownership))
                        continue;
                    released |= commands->GetQueueType() == RHICommandQueueType::Compute;
                    acquired |= batch == terminal;
                }
            }
            EXPECT_EQ(released, exported);
            EXPECT_EQ(acquired, exported);
        }

        GPUCompletionToken token;
        ASSERT_TRUE(InsertGPUCompletionPoint(token, tracker.Submit(recorded.plan)));
        ASSERT_TRUE(device.queuePlanFence);
        auto execution = RenderGraphValidationAccess::TakeExecution(first, std::move(recorded));
        ASSERT_TRUE(RenderGraphExecutionTestAccess::MarkAdopted(execution));
        ASSERT_TRUE(RenderGraphExecutionTestAccess::Commit(execution, token));
        EXPECT_EQ(tracker.Query(token), GPUCompletionStatus::Pending);
        for (size_t i = 0; i < handles.size(); ++i)
        {
            access[i] = first.GetRealizedAccess(handles[i]);
            const bool retainedCompute = access[i].uniformAccess.domain == GPUQueueDomain::Compute ||
                std::any_of(access[i].subresourceOverrides.begin(), access[i].subresourceOverrides.end(),
                    [](const auto& entry) { return entry.access.domain == GPUQueueDomain::Compute; });
            EXPECT_EQ(retainedCompute, (i == 0 && omit == Omit::ReadHistory) ||
                                       (i == 2 && omit == Omit::Neutral)) << i;
        }
        device.queuePlanFence->Signal(token.points[0].value);
        EXPECT_EQ(tracker.Query(token), GPUCompletionStatus::Completed);
        EXPECT_TRUE(execution.Retire());

        // Even completed work retains its queue domain. A fresh Graphics
        // graph may not relabel a Compute-owned read-only texture on import.
        RenderGraph next;
        const auto nextHandles = record(next, Omit::None);
        options.queuePolicy = RGQueuePolicy::GraphicsOnly;
        const auto compiled = compiler.Compile(next, options);
        if (omit != Omit::None)
        {
            EXPECT_FALSE(compiled);
            EXPECT_FALSE(next.GetCompileStats().compileValid);
            const auto& errors = next.GetCompileDiagnostics();
            EXPECT_TRUE(std::any_of(errors.begin(), errors.end(), [](const auto& error)
            {
                return error.find("GraphicsOnly plan cannot acquire") != std::string::npos &&
                       error.find("FroxelVolumetricInjection") != std::string::npos;
            }));
            continue;
        }
        ASSERT_TRUE(compiled);
        EXPECT_EQ(compiled.GetFinalQueuePolicy(), RGQueuePolicy::GraphicsOnly);
        FakeCommandContext graphics;
        RenderGraphValidationAccess::Execute(next, graphics);
        EXPECT_EQ(next.GetCompileStats().lastExecutedPassCount, 2u);
        for (const auto handle : nextHandles)
            EXPECT_EQ(next.GetRealizedAccess(handle).uniformAccess.domain, GPUQueueDomain::Graphics);
    }
}

TEST(RenderGraphValidation, GraphicsOnlyFallbackRejectsExternalNonGraphicsOwnership)
{
    FakeDevice device;
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(graph,
        RenderGraph::QueueExecutionMode::MultiQueue));

    RHIBufferDesc desc;
    desc.size = 256;
    desc.usage = RHIBufferUsage::CopyDst |
                 RHIBufferUsage::Structured;
    FakeBuffer buffer(desc);
    const RGBufferHandle resource = RenderGraphValidationAccess::ImportBuffer(graph,
        &buffer,
        MakeRHIBufferAccessSnapshot(
            RHIResourceState::CopySource,
            RHIShaderStage::None,
            GPUQueueDomain::Copy,
            RHIContentValidity::Valid));
    struct Data { RGBufferHandle buffer; };
    graph.AddPass<Data>(
        "CopyOwnedInput",
        RenderGraphPassType::Copy,
        [resource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.Write(
                resource, RHIResourceState::CopyDest);
        },
        [](const Data&, RHICommandContext&) {});
    graph.SetExportAccess(
        resource,
        MakeRHIAccessSnapshot(
            RHIResourceState::ShaderResource,
            RHIShaderStage::All,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Valid));
    RenderGraphValidationAccess::Compile(graph);
    EXPECT_FALSE(graph.GetCompileStats().compileValid);
    EXPECT_GT(graph.GetCompileStats().validationErrorCount, 0u);
}

TEST(RenderGraphValidation,
     MultiQueueKeepsOwnershipOnlyPlanForCopyOwnedGraphicsInput)
{
    FakeDevice device;
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsDefaultQueueFenceSignal = true;
    capabilities.supportsQueueSubmissionPlan = true;
    capabilities.queueTopology.completionMode =
        RHIQueueCompletionMode::NativeTimeline;
    capabilities.queueTopology.logicalQueueDomains = {
        GPUQueueDomain::Graphics,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Copy};
    capabilities.queueTopology.activeDomainCount = 3;

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RHIBufferDesc desc;
    desc.size = 256;
    desc.usage = RHIBufferUsage::Structured |
                 RHIBufferUsage::UnorderedAccess;
    FakeBuffer buffer(desc);
    const RGBufferHandle resource = RenderGraphValidationAccess::ImportBuffer(
        graph,
        &buffer,
        MakeRHIBufferAccessSnapshot(
            RHIResourceState::ShaderResource,
            RHIShaderStage::Compute,
            GPUQueueDomain::Copy,
            RHIContentValidity::Valid));
    struct Data
    {
        RGBufferHandle buffer;
    };
    graph.AddPass<Data>(
        "CopyOwnedGraphicsRead",
        RenderGraphPassType::Graphics,
        [resource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.ReadWrite(resource);
        },
        [](const Data&, RHICommandContext&) {});
    graph.SetExportAccess(
        resource,
        MakeRHIAccessSnapshot(
            RHIResourceState::ShaderResource,
            RHIShaderStage::AllGraphics,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Valid));

    RenderGraphCompileOptions options;
    options.queuePolicy = RGQueuePolicy::PreferMultiQueue;
    options.capabilities = capabilities;
    options.hasCapabilitySnapshot = true;
    RenderGraphValidationAccess::Compile(graph, options);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    EXPECT_EQ(RenderGraph::QueueExecutionMode::MultiQueue,
              graph.GetQueueExecutionMode());

    const RenderGraph::SubmissionPlan plan = graph.GetSubmissionPlan();
    EXPECT_TRUE(std::any_of(
        plan.queueBatches.begin(),
        plan.queueBatches.end(),
        [](const RenderGraph::PlannedQueueBatchDiagnostic& batch)
        {
            return batch.syntheticInitialRelease &&
                   batch.queue ==
                       RenderGraph::DiagnosticExecutionQueue::Copy;
        }));
    EXPECT_TRUE(std::any_of(
        plan.queueBatches.begin(),
        plan.queueBatches.end(),
        [](const RenderGraph::PlannedQueueBatchDiagnostic& batch)
        {
            return !batch.syntheticInitialRelease &&
                   batch.queue ==
                       RenderGraph::DiagnosticExecutionQueue::Graphics;
        }));
}

TEST(RenderGraphValidation, CompileFinalizesGraphicsOnlyFallbackBeforeRealization)
{
    FakeDevice device;
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsDefaultQueueFenceSignal = false;
    capabilities.supportsQueueSubmissionPlan = false;
    capabilities.queueTopology.logicalQueueDomains = {
        GPUQueueDomain::Graphics,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Copy};
    capabilities.queueTopology.activeDomainCount = 3;

    RenderGraph graph;
    RHIBufferDesc desc;
    desc.size = 256;
    desc.usage = RHIBufferUsage::CopyDst |
                 RHIBufferUsage::Structured;
    FakeBuffer buffer(desc);
    const RGBufferHandle resource = RenderGraphValidationAccess::ImportBuffer(graph,
        &buffer,
        MakeRHIBufferAccessSnapshot(
            RHIResourceState::Common,
            RHIShaderStage::None,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Valid));
    struct Data { RGBufferHandle buffer; };
    graph.AddPass<Data>(
        "FallbackCopy",
        RenderGraphPassType::Copy,
        [resource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.Write(
                resource, RHIResourceState::CopyDest);
        },
        [](const Data&, RHICommandContext&) {});
    graph.SetExportAccess(
        resource,
        MakeRHIAccessSnapshot(
            RHIResourceState::ShaderResource,
            RHIShaderStage::All,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Valid));
    RenderGraphCompileOptions options;
    options.queuePolicy = RGQueuePolicy::PreferMultiQueue;
    options.capabilities = capabilities;
    options.hasCapabilitySnapshot = true;
    RenderGraphCompiler compiler;
    CompiledRenderGraphPlan plan = compiler.Compile(graph, options);
    ASSERT_TRUE(plan);
    EXPECT_EQ(graph.GetQueueExecutionMode(),
              RenderGraph::QueueExecutionMode::GraphicsOnly);
    EXPECT_EQ(graph.GetCompileStats().requestedQueuePolicy,
              RGQueuePolicy::PreferMultiQueue);
    EXPECT_EQ(graph.GetCompileStats().finalQueuePolicy,
              RGQueuePolicy::GraphicsOnly);
    EXPECT_FALSE(graph.GetCompileStats().queueFallbackReason.empty());
    const RenderGraph::SubmissionPlan fallbackPlan =
        graph.GetSubmissionPlan();
    EXPECT_EQ(fallbackPlan.computeBatchCount, 0u);
    EXPECT_EQ(fallbackPlan.copyBatchCount, 0u);
    EXPECT_TRUE(std::all_of(
        fallbackPlan.queueBatches.begin(),
        fallbackPlan.queueBatches.end(),
        [](const RenderGraph::PlannedQueueBatchDiagnostic& batch)
        {
            return batch.queue ==
                RenderGraph::DiagnosticExecutionQueue::Graphics;
        }));

    FakeCommandContext graphicsContext;
    RenderGraphExecutionEnvironment environment;
    environment.device = &device;
    environment.graphicsContext = &graphicsContext;
    RenderGraphExecutor executor;
    RenderGraphExecution execution = executor.Prepare(plan, environment);
    ASSERT_TRUE(execution);
    EXPECT_EQ(graph.GetCompileStats().executionQueueMismatchCount, 0u);
    EXPECT_TRUE(std::all_of(
        graphicsContext.bufferBarriers.begin(),
        graphicsContext.bufferBarriers.end(),
        [](const RHIBufferBarrier& barrier)
        {
            return barrier.accessBefore.domain ==
                       GPUQueueDomain::Graphics &&
                   barrier.accessAfter.domain ==
                       GPUQueueDomain::Graphics &&
                   !HasDependencyKind(
                       barrier.dependencyKind,
                       RHIDependencyKind::Ownership);
        }));
}

TEST(RenderGraphValidation, ClearAndRecompile)
{
    RenderGraph graph;

    // First frame
    RHITextureDesc texDesc = RHITextureDesc::RenderTarget(512, 512, RHIFormat::RGBA8_UNORM);
    auto tex1 = graph.CreateTexture(texDesc);

    graph.AddPass<SimplePassData>(
        "Frame1Pass",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, SimplePassData& data)
        {
            data.colorTarget = builder.Write(tex1, RHIResourceState::RenderTarget);
        },
        [](const SimplePassData&, RHICommandContext&) {});

    graph.SetExportState(tex1, RHIResourceState::Present);
    RenderGraphValidationAccess::Compile(graph);

    // Clear for next frame
    RenderGraphValidationAccess::Reset(graph);

    // Second frame - different setup
    auto tex2 = graph.CreateTexture(texDesc);
    auto tex3 = graph.CreateTexture(texDesc);

    struct TwoPassData { RGTextureHandle t1; RGTextureHandle t2; };
    graph.AddPass<TwoPassData>(
        "Frame2Pass1",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, TwoPassData& data)
        {
            data.t1 = builder.Write(tex2, RHIResourceState::RenderTarget);
        },
        [](const TwoPassData&, RHICommandContext&) {});

    graph.AddPass<TwoPassData>(
        "Frame2Pass2",
        RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, TwoPassData& data)
        {
            data.t1 = builder.Read(tex2);
            data.t2 = builder.Write(tex3, RHIResourceState::RenderTarget);
        },
        [](const TwoPassData&, RHICommandContext&) {});

    graph.SetExportState(tex3, RHIResourceState::Present);
    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_EQ(stats.totalPasses, 2u);
}

TEST(RenderGraphValidation, InvalidTextureUsageIsReported)
{
    RenderGraph graph;
    RGTextureHandle invalidTexture;
    invalidTexture.index = 777;
    invalidTexture.graphIdentity = graph.GetGraphIdentity();
    invalidTexture.recordingGeneration = graph.GetRecordingGeneration();

    graph.AddPass<SimplePassData>(
        "InvalidTextureUsage",
        RenderGraphPassType::Graphics,
        [invalidTexture](RenderGraphBuilder& builder, SimplePassData& data)
        {
            data.colorTarget = builder.Write(invalidTexture, RHIResourceState::RenderTarget);
        },
        [](const SimplePassData&, RHICommandContext&) {});

    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_EQ(stats.totalPasses, 1u);
    EXPECT_FALSE(stats.compileValid);
    EXPECT_EQ(stats.invalidResourceUsageCount, 1u);
    EXPECT_EQ(stats.validationErrorCount, 1u);
    EXPECT_FALSE(stats.executionOrderFallbackUsed);
}

TEST(RenderGraphValidation, ForeignHandlesAreRejectedBeforePassUsageRecording)
{
    RenderGraph sourceGraph;
    RenderGraph destinationGraph;
    EXPECT_NE(sourceGraph.GetGraphIdentity(), 0u);
    EXPECT_NE(destinationGraph.GetGraphIdentity(), 0u);
    EXPECT_NE(sourceGraph.GetGraphIdentity(), destinationGraph.GetGraphIdentity());
    EXPECT_EQ(sourceGraph.GetRecordingGeneration(), 1u);
    EXPECT_EQ(destinationGraph.GetRecordingGeneration(), 1u);

    const RHITextureDesc textureDesc =
        RHITextureDesc::RenderTarget(32, 32, RHIFormat::RGBA16_FLOAT);
    RHIBufferDesc bufferDesc;
    bufferDesc.size = 64;
    bufferDesc.usage = RHIBufferUsage::ShaderResource;

    const RGTextureHandle foreignTexture = sourceGraph.CreateTexture(textureDesc);
    const RGBufferHandle foreignBuffer = sourceGraph.CreateBuffer(bufferDesc);
    const RGTextureHandle localTexture = destinationGraph.CreateTexture(textureDesc);
    const RGBufferHandle localBuffer = destinationGraph.CreateBuffer(bufferDesc);
    bool foreignTextureRejected = false;
    bool foreignBufferRejected = false;
    bool localTextureAccepted = false;
    bool localBufferAccepted = false;

    struct ProvenancePassData
    {
        RGTextureHandle foreignTexture;
        RGBufferHandle foreignBuffer;
        RGTextureHandle localTexture;
        RGBufferHandle localBuffer;
    };
    destinationGraph.AddPass<ProvenancePassData>(
        "RejectForeignProvenance",
        RenderGraphPassType::Graphics,
        [foreignTexture,
         foreignBuffer,
         localTexture,
         localBuffer,
         &foreignTextureRejected,
         &foreignBufferRejected,
         &localTextureAccepted,
         &localBufferAccepted](
            RenderGraphBuilder& builder,
            ProvenancePassData& data)
        {
            data.foreignTexture = builder.Write(
                foreignTexture, RHIResourceState::RenderTarget);
            data.foreignBuffer = builder.Read(
                foreignBuffer, RHIShaderStage::Vertex);
            builder.SetDepthStencil(foreignTexture);
            builder.Read(RGTextureHandle{});
            builder.Write(RGBufferHandle{});
            data.localTexture = builder.Write(
                localTexture, RHIResourceState::RenderTarget);
            data.localBuffer = builder.Write(
                localBuffer, RHIResourceState::UnorderedAccess);
            foreignTextureRejected = !data.foreignTexture.IsValid();
            foreignBufferRejected = !data.foreignBuffer.IsValid();
            localTextureAccepted = data.localTexture.IsValid();
            localBufferAccepted = data.localBuffer.IsValid();
        },
        [](const ProvenancePassData&, RHICommandContext&) {});

    EXPECT_TRUE(foreignTextureRejected);
    EXPECT_TRUE(foreignBufferRejected);
    EXPECT_TRUE(localTextureAccepted);
    EXPECT_TRUE(localBufferAccepted);

    EXPECT_EQ(destinationGraph.GetTextureDesc(foreignTexture), nullptr);
    EXPECT_EQ(destinationGraph.GetBufferDesc(foreignBuffer), nullptr);
    EXPECT_EQ(destinationGraph.GetRealizedAccess(foreignTexture).uniformAccess.layout,
              RHIResourceLayout::Undefined);
    EXPECT_EQ(destinationGraph.GetRealizedAccess(foreignBuffer).uniformAccess.layout,
              RHIResourceLayout::Undefined);

    destinationGraph.SetExportState(foreignTexture, RHIResourceState::Present);
    destinationGraph.SetExportState(localTexture, RHIResourceState::Present);
    RenderGraphValidationAccess::Compile(destinationGraph);
    EXPECT_FALSE(destinationGraph.GetCompileStats().compileValid);
    EXPECT_EQ(destinationGraph.GetCompileStats().invalidResourceUsageCount, 3u);
    ASSERT_FALSE(destinationGraph.GetCompileDiagnostics().empty());
    EXPECT_NE(destinationGraph.GetCompileDiagnostics().front().find("invalid"),
              std::string::npos);
}

TEST(RenderGraphValidation, ImportedIdentityRequiresCurrentWholeOwnedTexture)
{
    const auto desc = RHITextureDesc::RenderTarget(32, 32, RHIFormat::RGBA16_FLOAT);
    RenderGraph graph;
    RenderGraph foreign;
    RHITextureRef first(new FakeTexture(desc));
    RHITextureRef second(new FakeTexture(desc));
    const auto original = graph.ImportTexture(first, RHIResourceState::Common);
    const auto other = foreign.ImportTexture(second, RHIResourceState::Common);
    ASSERT_TRUE(original.IsValid());
    ASSERT_TRUE(other.IsValid());
    ASSERT_EQ(original.index, other.index);
    const auto id = graph.GetImportedTextureInstanceId(original);
    ASSERT_TRUE(id.IsValid());
    EXPECT_EQ(first->GetResourceInstanceId(), id);
    EXPECT_NE(second->GetResourceInstanceId(), id);
    EXPECT_FALSE(graph.GetImportedTextureInstanceId(other).IsValid());
    EXPECT_FALSE(graph.GetImportedTextureInstanceId({}).IsValid());
    EXPECT_FALSE(graph.GetImportedTextureInstanceId(original.Subresource(0)).IsValid());
    auto malformed = original;
    malformed.subresourceRange = RHISubresourceRange::Mip(0);
    EXPECT_FALSE(graph.GetImportedTextureInstanceId(malformed).IsValid());
    malformed = original;
    malformed.index = RVX_INVALID_INDEX - 1u;
    EXPECT_FALSE(graph.GetImportedTextureInstanceId(malformed).IsValid());
    EXPECT_FALSE(graph.GetImportedTextureInstanceId(graph.CreateTexture(desc)).IsValid());
    const auto borrowed = RenderGraphValidationAccess::ImportTexture(
        graph, second.Get(), RHIResourceState::Common);
    ASSERT_TRUE(borrowed.IsValid());
    EXPECT_FALSE(graph.GetImportedTextureInstanceId(borrowed).IsValid());
    EXPECT_FALSE(graph.GetImportedTextureInstanceId(
        graph.ImportTexture(RHITextureRef{}, RHIResourceState::Common)).IsValid());
    RenderGraphValidationAccess::Reset(graph);
    const auto replacement = graph.ImportTexture(second, RHIResourceState::Common);
    EXPECT_FALSE(graph.GetImportedTextureInstanceId(original).IsValid());
    EXPECT_EQ(graph.GetImportedTextureInstanceId(replacement), second->GetResourceInstanceId());
}

TEST(RenderGraphValidation, ClearInvalidatesOldHandleGenerationWithoutChangingGraphIdentity)
{
    RenderGraph graph;
    const uint64 graphIdentity = graph.GetGraphIdentity();
    const uint64 firstGeneration = graph.GetRecordingGeneration();
    EXPECT_NE(graphIdentity, 0u);
    EXPECT_NE(firstGeneration, 0u);

    const RHITextureDesc textureDesc =
        RHITextureDesc::RenderTarget(32, 32, RHIFormat::RGBA16_FLOAT);
    RHIBufferDesc bufferDesc;
    bufferDesc.size = 64;
    bufferDesc.usage = RHIBufferUsage::ShaderResource;

    const RGTextureHandle oldTexture = graph.CreateTexture(textureDesc);
    const RGBufferHandle oldBuffer = graph.CreateBuffer(bufferDesc);
    const RGTextureHandle oldSubresource = oldTexture.Subresource(0);
    const RGBufferHandle oldRange = oldBuffer.Range(8, 16);
    EXPECT_EQ(oldSubresource.graphIdentity, oldTexture.graphIdentity);
    EXPECT_EQ(oldSubresource.recordingGeneration, oldTexture.recordingGeneration);
    EXPECT_EQ(oldRange.graphIdentity, oldBuffer.graphIdentity);
    EXPECT_EQ(oldRange.recordingGeneration, oldBuffer.recordingGeneration);

    RenderGraphValidationAccess::Reset(graph);
    EXPECT_EQ(graph.GetGraphIdentity(), graphIdentity);
    EXPECT_NE(graph.GetRecordingGeneration(), firstGeneration);
    EXPECT_NE(graph.GetRecordingGeneration(), 0u);

    const RGTextureHandle currentTexture = graph.CreateTexture(textureDesc);
    const RGBufferHandle currentBuffer = graph.CreateBuffer(bufferDesc);
    EXPECT_EQ(currentTexture.index, oldTexture.index);
    EXPECT_EQ(currentBuffer.index, oldBuffer.index);
    EXPECT_NE(currentTexture.recordingGeneration, oldTexture.recordingGeneration);
    EXPECT_NE(currentBuffer.recordingGeneration, oldBuffer.recordingGeneration);
    EXPECT_EQ(graph.GetTextureDesc(oldTexture), nullptr);
    EXPECT_EQ(graph.GetBufferDesc(oldBuffer), nullptr);
    EXPECT_NE(graph.GetTextureDesc(currentTexture), nullptr);
    EXPECT_NE(graph.GetBufferDesc(currentBuffer), nullptr);
    bool staleTextureRejected = false;
    bool staleBufferRejected = false;
    bool currentTextureAccepted = false;
    bool currentBufferAccepted = false;

    struct StaleHandlePassData
    {
        RGTextureHandle staleTexture;
        RGBufferHandle staleBuffer;
        RGTextureHandle currentTexture;
        RGBufferHandle currentBuffer;
    };
    graph.AddPass<StaleHandlePassData>(
        "RejectStaleGeneration",
        RenderGraphPassType::Graphics,
        [oldTexture,
         oldBuffer,
         currentTexture,
         currentBuffer,
         &staleTextureRejected,
         &staleBufferRejected,
         &currentTextureAccepted,
         &currentBufferAccepted](
            RenderGraphBuilder& builder,
            StaleHandlePassData& data)
        {
            data.staleTexture = builder.Read(oldTexture);
            data.staleBuffer = builder.Write(
                oldBuffer, RHIResourceState::UnorderedAccess);
            data.currentTexture = builder.Write(
                currentTexture, RHIResourceState::RenderTarget);
            data.currentBuffer = builder.Write(
                currentBuffer, RHIResourceState::UnorderedAccess);
            staleTextureRejected = !data.staleTexture.IsValid();
            staleBufferRejected = !data.staleBuffer.IsValid();
            currentTextureAccepted = data.currentTexture.IsValid();
            currentBufferAccepted = data.currentBuffer.IsValid();
        },
        [](const StaleHandlePassData&, RHICommandContext&) {});

    EXPECT_TRUE(staleTextureRejected);
    EXPECT_TRUE(staleBufferRejected);
    EXPECT_TRUE(currentTextureAccepted);
    EXPECT_TRUE(currentBufferAccepted);

    graph.SetExportState(currentTexture, RHIResourceState::Present);
    RenderGraphValidationAccess::Compile(graph);
    EXPECT_FALSE(graph.GetCompileStats().compileValid);
    EXPECT_EQ(graph.GetCompileStats().invalidResourceUsageCount, 2u);
    ASSERT_FALSE(graph.GetCompileDiagnostics().empty());
    EXPECT_NE(graph.GetCompileDiagnostics().front().find("invalid"),
              std::string::npos);
}

TEST(RenderGraphValidation, ResourceDescriptionQueriesStayStableDuringDefinitionGrowth)
{
    RenderGraph graph;

    RHITextureDesc firstTextureDesc =
        RHITextureDesc::RenderTarget(320, 180, RHIFormat::RGBA16_FLOAT);
    RHIBufferDesc firstBufferDesc;
    firstBufferDesc.size = 4096;
    firstBufferDesc.usage = RHIBufferUsage::ShaderResource;

    const RGTextureHandle firstTexture = graph.CreateTexture(firstTextureDesc);
    const RGBufferHandle firstBuffer = graph.CreateBuffer(firstBufferDesc);
    const RHITextureDesc* stableTextureDesc = graph.GetTextureDesc(firstTexture);
    const RHIBufferDesc* stableBufferDesc = graph.GetBufferDesc(firstBuffer);
    ASSERT_NE(nullptr, stableTextureDesc);
    ASSERT_NE(nullptr, stableBufferDesc);

    // Pass setup is allowed to query an existing resource and then declare or
    // import more resources. Those mutations must not invalidate the query.
    for (uint32 index = 0; index < 512; ++index)
    {
        RHITextureDesc textureDesc = RHITextureDesc::RenderTarget(
            16 + index,
            16,
            RHIFormat::RGBA8_UNORM);
        graph.CreateTexture(textureDesc);

        RHIBufferDesc bufferDesc;
        bufferDesc.size = 64 + index;
        bufferDesc.usage = RHIBufferUsage::UnorderedAccess;
        graph.CreateBuffer(bufferDesc);
    }

    EXPECT_EQ(stableTextureDesc, graph.GetTextureDesc(firstTexture));
    EXPECT_EQ(RHIFormat::RGBA16_FLOAT, stableTextureDesc->format);
    EXPECT_EQ(320u, stableTextureDesc->width);
    EXPECT_EQ(180u, stableTextureDesc->height);
    EXPECT_EQ(stableBufferDesc, graph.GetBufferDesc(firstBuffer));
    EXPECT_EQ(4096u, stableBufferDesc->size);
    EXPECT_EQ(RHIBufferUsage::ShaderResource, stableBufferDesc->usage);
}

TEST(RenderGraphValidation, InvalidBufferUsageIsReported)
{
    RenderGraph graph;
    RGBufferHandle invalidBuffer;
    invalidBuffer.index = 888;
    invalidBuffer.graphIdentity = graph.GetGraphIdentity();
    invalidBuffer.recordingGeneration = graph.GetRecordingGeneration();

    struct InvalidBufferPassData
    {
        RGBufferHandle buffer;
    };

    graph.AddPass<InvalidBufferPassData>(
        "InvalidBufferUsage",
        RenderGraphPassType::Compute,
        [invalidBuffer](RenderGraphBuilder& builder, InvalidBufferPassData& data)
        {
            data.buffer = builder.Write(invalidBuffer, RHIResourceState::UnorderedAccess);
        },
        [](const InvalidBufferPassData&, RHICommandContext&) {});

    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_EQ(stats.totalPasses, 1u);
    EXPECT_FALSE(stats.compileValid);
    EXPECT_EQ(stats.invalidResourceUsageCount, 1u);
    EXPECT_EQ(stats.validationErrorCount, 1u);
    EXPECT_FALSE(stats.executionOrderFallbackUsed);
}

TEST(RenderGraphValidation, EmptyPassUsageIsReported)
{
    RenderGraph graph;

    graph.AddPass<SimplePassData>(
        "EmptyUsage",
        RenderGraphPassType::Graphics,
        [](RenderGraphBuilder&, SimplePassData&) {},
        [](const SimplePassData&, RHICommandContext&) {});

    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_EQ(stats.totalPasses, 1u);
    EXPECT_TRUE(stats.compileValid);
    EXPECT_EQ(stats.emptyPassUsageCount, 1u);
    EXPECT_EQ(stats.validationWarningCount, 1u);
}

TEST(RenderGraphValidation, DeclaredNoWorkKeepsThePassSlotAndCulling)
{
    RenderGraph graph;
    graph.AddPass<SimplePassData>(
        "StaticView", RenderGraphPassType::Graphics,
        [](RenderGraphBuilder& builder, SimplePassData&)
        {
            builder.DeclareNoWork();
            builder.DeclareNoWork();
        },
        [](const SimplePassData&, RHICommandContext&) { FAIL() << "Inactive pass executed"; });
    RenderGraphValidationAccess::Compile(graph);
    const auto& stats = graph.GetCompileStats();
    EXPECT_TRUE(stats.compileValid);
    EXPECT_EQ(stats.totalPasses, 1u);
    EXPECT_EQ(stats.culledPasses, 1u);
    EXPECT_EQ(stats.emptyPassUsageCount, 1u);
    EXPECT_EQ(stats.validationWarningCount, 0u);
    FakeCommandContext commandContext;
    RenderGraphValidationAccess::Execute(graph, commandContext);
    EXPECT_FALSE(graph.DidPassSucceed(0, "StaticView"));
}

TEST(RenderGraphValidation, DeclaredNoWorkRejectsResourceAccessInEitherOrder)
{
    for (bool declareFirst : {false, true})
    {
        RenderGraph graph;
        RHIBufferDesc desc;
        desc.size = 1024;
        desc.usage = RHIBufferUsage::UnorderedAccess;
        const auto output = graph.CreateBuffer(desc);
        graph.AddPass<SimplePassData>(
            "ConflictingSetup", RenderGraphPassType::Compute,
            [=](RenderGraphBuilder& builder, SimplePassData&)
            {
                if (declareFirst)
                    builder.DeclareNoWork();
                builder.Write(output, RHIResourceState::UnorderedAccess);
                if (!declareFirst)
                    builder.DeclareNoWork();
            },
            [](const SimplePassData&, RHICommandContext&) {});
        RenderGraphValidationAccess::Compile(graph);
        const auto& stats = graph.GetCompileStats();
        EXPECT_FALSE(stats.compileValid);
        EXPECT_EQ(0u, stats.invalidResourceUsageCount);
        EXPECT_GT(stats.validationErrorCount, 0u);
    }
}

TEST(RenderGraphValidation, ShaderStageMismatchWarningsDoNotInvalidateCompile)
{
    FakeDevice device;
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);

    RHITextureRef inputTexture =
        device.CreateTexture(RHITextureDesc::Texture2D(32, 32, RHIFormat::RGBA16_FLOAT));
    ASSERT_NE(inputTexture.Get(), nullptr);

    RGTextureHandle input = RenderGraphValidationAccess::ImportTexture(graph, inputTexture.Get(), RHIResourceState::ShaderResource);
    RGTextureHandle computeOutput =
        graph.CreateTexture(RHITextureDesc::RenderTarget(32, 32, RHIFormat::RGBA16_FLOAT));
    RGTextureHandle rayTracingOutput =
        graph.CreateTexture(RHITextureDesc::RenderTarget(32, 32, RHIFormat::RGBA16_FLOAT));

    struct StageMismatchData
    {
        RGTextureHandle input;
        RGTextureHandle output;
    };

    graph.AddPass<StageMismatchData>(
        "ComputeReadsDefaultGraphicsStage",
        RenderGraphPassType::Compute,
        [input, computeOutput](RenderGraphBuilder& builder, StageMismatchData& data)
        {
            data.input = builder.Read(input);
            data.output = builder.Write(computeOutput, RHIResourceState::UnorderedAccess);
        },
        [](const StageMismatchData&, RHICommandContext&) {});

    graph.AddPass<StageMismatchData>(
        "RayTracingReadsPixelStage",
        RenderGraphPassType::RayTracing,
        [input, rayTracingOutput](RenderGraphBuilder& builder, StageMismatchData& data)
        {
            data.input = builder.Read(input, RHIResourceState::ShaderResource, RHIShaderStage::Pixel);
            data.output = builder.Write(rayTracingOutput, RHIResourceState::UnorderedAccess);
        },
        [](const StageMismatchData&, RHICommandContext&) {});

    graph.SetExportState(computeOutput, RHIResourceState::ShaderResource);
    graph.SetExportState(rayTracingOutput, RHIResourceState::ShaderResource);
    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_TRUE(stats.compileValid);
    EXPECT_EQ(stats.shaderStageMismatchUsageCount, 2u);
    EXPECT_EQ(stats.validationWarningCount, 2u);
    EXPECT_EQ(stats.validationErrorCount, 0u);

    const std::vector<std::string>& diagnostics = graph.GetCompileDiagnostics();
    ASSERT_EQ(diagnostics.size(), 2u);
    EXPECT_NE(diagnostics[0].find("ComputeReadsDefaultGraphicsStage"), std::string::npos);
    EXPECT_NE(diagnostics[1].find("RayTracingReadsPixelStage"), std::string::npos);
}

TEST(RenderGraphValidation, IncompatiblePassStateIsReported)
{
    RenderGraph graph;
    RGTextureHandle invalidTexture;
    invalidTexture.index = 999;
    invalidTexture.graphIdentity = graph.GetGraphIdentity();
    invalidTexture.recordingGeneration = graph.GetRecordingGeneration();

    graph.AddPass<SimplePassData>(
        "ComputeRenderTargetState",
        RenderGraphPassType::Compute,
        [invalidTexture](RenderGraphBuilder& builder, SimplePassData& data)
        {
            data.colorTarget = builder.Write(invalidTexture, RHIResourceState::RenderTarget);
        },
        [](const SimplePassData&, RHICommandContext&) {});

    RenderGraphValidationAccess::Compile(graph);

    const auto& stats = graph.GetCompileStats();
    EXPECT_EQ(stats.totalPasses, 1u);
    EXPECT_FALSE(stats.compileValid);
    EXPECT_EQ(stats.invalidResourceUsageCount, 1u);
    EXPECT_EQ(stats.incompatibleStateUsageCount, 1u);
    EXPECT_EQ(stats.validationErrorCount, 2u);
    EXPECT_FALSE(stats.executionOrderFallbackUsed);
}

TEST(RenderGraphValidation,
     PooledLeaseDiscardFirstUseDoesNotMaterializeUnplannedOwnership)
{
    FakeDevice device;
    device.EnableTimelineRetirement();
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsQueueSubmissionPlan = true;

    TransientResourcePool pool;
    pool.Initialize(&device);
    pool.BeginFrame();

    RHITextureDesc discardTextureDesc = RHITextureDesc::RenderTarget(
        96, 64, RHIFormat::RGBA16_FLOAT);
    discardTextureDesc.usage = RHITextureUsage::RenderTarget |
        RHITextureUsage::ShaderResource |
        RHITextureUsage::UnorderedAccess;

    RHIBufferDesc discardBufferDesc;
    discardBufferDesc.size = 1024;
    discardBufferDesc.usage = RHIBufferUsage::Structured |
        RHIBufferUsage::UnorderedAccess;

    TransientTextureLease seededDiscardTexture =
        pool.AcquireTextureLease(discardTextureDesc);
    TransientBufferLease seededDiscardBuffer =
        pool.AcquireBufferLease(discardBufferDesc);
    ASSERT_TRUE(seededDiscardTexture);
    ASSERT_TRUE(seededDiscardBuffer);

    RHITexture* const seededDiscardTextureResource =
        seededDiscardTexture.texture;
    RHIBuffer* const seededDiscardBufferResource =
        seededDiscardBuffer.buffer;
    const RHITextureAccessSnapshot pooledTextureAccess =
        MakeRHITextureAccessSnapshot(
            RHIResourceState::Common,
            RHIShaderStage::None,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Valid);
    const RHIBufferAccessSnapshot pooledBufferAccess =
        MakeRHIBufferAccessSnapshot(
            RHIResourceState::Common,
            RHIShaderStage::None,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Valid);
    pool.ReleaseTexture(
        seededDiscardTexture.texture, pooledTextureAccess);
    pool.ReleaseBuffer(
        seededDiscardBuffer.buffer, pooledBufferAccess);

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RenderGraphValidationAccess::SetTransientResourcePool(graph, &pool);

    const RGTextureHandle discardTexture =
        graph.CreateTexture(discardTextureDesc);
    const RGBufferHandle discardBuffer =
        graph.CreateBuffer(discardBufferDesc);

    struct ComputeWriteData
    {
        RGTextureHandle discardTexture;
        RGBufferHandle discardBuffer;
    };
    graph.AddPass<ComputeWriteData>(
        "PooledLeaseFirstUseComputeWrites",
        RenderGraphPassType::Compute,
        [discardTexture, discardBuffer](
            RenderGraphBuilder& builder,
            ComputeWriteData& data)
        {
            data.discardTexture = builder.Write(
                discardTexture,
                MakeRGAccessDesc(
                    RHIResourceState::UnorderedAccess,
                    RHIShaderStage::Compute,
                    RHIDiscardIntent::Discard));
            data.discardBuffer = builder.Write(
                discardBuffer,
                MakeRGAccessDesc(
                    RHIResourceState::UnorderedAccess,
                    RHIShaderStage::Compute,
                    RHIDiscardIntent::Discard));
        },
        [](const ComputeWriteData&, RHICommandContext&) {});

    const RHIAccessSnapshot exportAccess = MakeRHIAccessSnapshot(
        RHIResourceState::Common,
        RHIShaderStage::None,
        GPUQueueDomain::Graphics,
        RHIContentValidity::Valid);
    graph.SetExportAccess(discardTexture, exportAccess);
    graph.SetExportAccess(discardBuffer, exportAccess);

    RenderGraphCompileOptions options;
    options.queuePolicy = RGQueuePolicy::PreferMultiQueue;
    options.capabilities = capabilities;
    options.hasCapabilitySnapshot = true;
    options.canonicalizeTransientPoolAccess = true;
    RenderGraphCompiler compiler;
    ASSERT_TRUE(compiler.Compile(graph, options));
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    ASSERT_EQ(RenderGraph::QueueExecutionMode::MultiQueue,
              graph.GetQueueExecutionMode());

    const RenderGraph::SubmissionPlan planned = graph.GetSubmissionPlan();
    const auto initialReleaseBatch = std::find_if(
        planned.queueBatches.begin(),
        planned.queueBatches.end(),
        [](const RenderGraph::PlannedQueueBatchDiagnostic& batch)
        {
            return batch.syntheticInitialRelease &&
                batch.queue ==
                    RenderGraph::DiagnosticExecutionQueue::Graphics;
        });
    EXPECT_EQ(initialReleaseBatch, planned.queueBatches.end());

    RenderGraph::RecordedQueueSubmission recorded;
    ASSERT_TRUE(RenderGraphValidationAccess::RecordQueueSubmission(
        graph, recorded));
    ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(recorded.plan));

    RHITexture* const discardTextureResource =
        RenderGraphValidationAccess::GetTexture(graph, discardTexture);
    RHIBuffer* const discardBufferResource =
        RenderGraphValidationAccess::GetBuffer(graph, discardBuffer);
    ASSERT_EQ(seededDiscardTextureResource, discardTextureResource);
    ASSERT_EQ(seededDiscardBufferResource, discardBufferResource);
    EXPECT_EQ(1u, pool.GetStats().textureHits);
    EXPECT_EQ(1u, pool.GetStats().bufferHits);

    const auto computeBatch = std::find_if(
        recorded.plan.batches.begin(),
        recorded.plan.batches.end(),
        [](const RHIQueueSubmissionBatch& batch)
        {
            return batch.queueType == RHICommandQueueType::Compute;
        });
    ASSERT_NE(computeBatch, recorded.plan.batches.end());
    const uint32 computeBatchIndex = static_cast<uint32>(
        std::distance(recorded.plan.batches.begin(), computeBatch));
    ASSERT_LT(computeBatchIndex, recorded.ownedContexts.size());
    const auto& computeContext = *static_cast<FakeCommandContext*>(
        recorded.ownedContexts[computeBatchIndex].Get());

    const auto findTextureFirstUse = [](
        const FakeCommandContext& context,
        RHITexture* target,
        RHIDiscardIntent discardIntent)
    {
        return std::find_if(
            context.textureBarriers.begin(),
            context.textureBarriers.end(),
            [target, discardIntent](const RHITextureBarrier& barrier)
            {
                return barrier.texture == target &&
                    barrier.stateAfter ==
                        RHIResourceState::UnorderedAccess &&
                    barrier.accessAfter.domain ==
                        GPUQueueDomain::Compute &&
                    barrier.discardIntent == discardIntent;
            });
    };
    const auto findBufferFirstUse = [](
        const FakeCommandContext& context,
        RHIBuffer* target,
        RHIDiscardIntent discardIntent)
    {
        return std::find_if(
            context.bufferBarriers.begin(),
            context.bufferBarriers.end(),
            [target, discardIntent](const RHIBufferBarrier& barrier)
            {
                return barrier.buffer == target &&
                    barrier.stateAfter ==
                        RHIResourceState::UnorderedAccess &&
                    barrier.accessAfter.domain ==
                        GPUQueueDomain::Compute &&
                    barrier.discardIntent == discardIntent;
            });
    };

    const auto discardTextureBarrier = findTextureFirstUse(
        computeContext,
        discardTextureResource,
        RHIDiscardIntent::Discard);
    ASSERT_NE(discardTextureBarrier,
              computeContext.textureBarriers.end());
    EXPECT_EQ(GPUQueueDomain::Compute,
              discardTextureBarrier->accessBefore.domain);
    EXPECT_EQ(RHIResourceLayout::Undefined,
              discardTextureBarrier->accessBefore.layout);
    EXPECT_EQ(RHIContentValidity::Invalid,
              discardTextureBarrier->accessBefore.contentValidity);
    EXPECT_TRUE(HasDependencyKind(
        discardTextureBarrier->dependencyKind,
        RHIDependencyKind::Discard));
    EXPECT_FALSE(HasDependencyKind(
        discardTextureBarrier->dependencyKind,
        RHIDependencyKind::Ownership));

    const auto discardBufferBarrier = findBufferFirstUse(
        computeContext,
        discardBufferResource,
        RHIDiscardIntent::Discard);
    ASSERT_NE(discardBufferBarrier,
              computeContext.bufferBarriers.end());
    EXPECT_EQ(GPUQueueDomain::Compute,
              discardBufferBarrier->accessBefore.domain);
    EXPECT_EQ(RHIResourceLayout::Undefined,
              discardBufferBarrier->accessBefore.layout);
    EXPECT_EQ(RHIContentValidity::Invalid,
              discardBufferBarrier->accessBefore.contentValidity);
    EXPECT_TRUE(HasDependencyKind(
        discardBufferBarrier->dependencyKind,
        RHIDependencyKind::Discard));
    EXPECT_FALSE(HasDependencyKind(
        discardBufferBarrier->dependencyKind,
        RHIDependencyKind::Ownership));

    RenderGraphExecution execution =
        RenderGraphValidationAccess::TakeExecution(
            graph, std::move(recorded));
    ASSERT_TRUE(execution);
    EXPECT_TRUE(execution.AbortUnsubmitted());
    RenderGraphValidationAccess::Reset(graph);
    pool.EndFrame();
    pool.Shutdown();
}

TEST(RenderGraphValidation,
     PooledComputeDiscardRejectsSameDescriptorFromGraphicsShaderRead)
{
    FakeDevice device;
    device.EnableTimelineRetirement();
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsQueueSubmissionPlan = true;

    RenderSubmissionTracker tracker;
    ASSERT_TRUE(tracker.Initialize(&device));
    TransientResourcePool pool;
    pool.Initialize(&device, &tracker);
    pool.BeginFrame();
    RHITextureDesc desc = RHITextureDesc::RenderTarget(96, 64, RHIFormat::RGBA16_FLOAT);
    desc.usage = desc.usage | RHITextureUsage::UnorderedAccess;
    desc.debugName = "FroxelVolumetricOpaqueComposite";
    TransientTextureLease priorComposite = pool.AcquireTextureLease(desc);
    ASSERT_TRUE(priorComposite);
    RHITexture* const exported = priorComposite.texture;
    FakeCommandContext priorContext;
    const GPUCompletionPoint point = tracker.Submit(&priorContext);
    GPUCompletionToken completion;
    ASSERT_TRUE(InsertGPUCompletionPoint(completion, point));
    ASSERT_TRUE(priorComposite.Commit(completion, MakeRHITextureAccessSnapshot(
        RHIResourceState::ShaderResource,
        RHIShaderStage::Pixel,
        GPUQueueDomain::Graphics,
        RHIContentValidity::Valid)));
    ASSERT_EQ(GPUCompletionStatus::Completed, tracker.Query(completion));

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RenderGraphValidationAccess::SetTransientResourcePool(graph, &pool);
    desc.debugName = "DeferredReflectionGuide";
    const RGTextureHandle guide = graph.CreateTexture(desc);
    graph.AddPass<RGTextureHandle>(
        "DeferredLightingWritesGuide",
        RenderGraphPassType::Compute,
        [guide](RenderGraphBuilder& builder, RGTextureHandle& output)
        {
            output = builder.Write(
                guide, MakeRGAccessDesc(RHIResourceState::UnorderedAccess,
                                        RHIShaderStage::Compute,
                                        RHIDiscardIntent::Discard));
        },
        [](const RGTextureHandle&, RHICommandContext&) {});
    graph.SetExportState(guide, RHIResourceState::Common);

    RenderGraphCompileOptions options;
    options.queuePolicy = RGQueuePolicy::PreferMultiQueue;
    options.capabilities = capabilities;
    options.hasCapabilitySnapshot = true;
    options.canonicalizeTransientPoolAccess = true;
    RenderGraphCompiler compiler;
    ASSERT_TRUE(compiler.Compile(graph, options));
    EXPECT_EQ(RenderGraph::QueueExecutionMode::MultiQueue, graph.GetQueueExecutionMode());

    RenderGraph::RecordedQueueSubmission recorded;
    ASSERT_TRUE(RenderGraphValidationAccess::RecordQueueSubmission(graph, recorded));
    RHITexture* const realizedGuide = RenderGraphValidationAccess::GetTexture(graph, guide);
    ASSERT_NE(nullptr, realizedGuide);
    EXPECT_NE(exported, realizedGuide);
    EXPECT_EQ(0u, pool.GetStats().textureHits);

    // Rejecting the shader-readable texture on the Compute route leaves it
    // available to a consumer whose first barrier honors its current state.
    TransientTextureLease readable = pool.AcquireTextureLease(desc);
    ASSERT_TRUE(readable);
    EXPECT_EQ(exported, readable.texture);
    EXPECT_EQ(RHIResourceState::ShaderResource,
              ProjectRHIResourceState(readable.accessSnapshot.uniformAccess));
    EXPECT_TRUE(readable.AbortUnsubmitted());

    RenderGraphExecution execution =
        RenderGraphValidationAccess::TakeExecution(graph, std::move(recorded));
    ASSERT_TRUE(execution);
    EXPECT_TRUE(execution.AbortUnsubmitted());
    RenderGraphValidationAccess::Reset(graph);
    pool.EndFrame();
    pool.Shutdown();
}

TEST(RenderGraphValidation,
     CanonicalTransientPoolAccessReturnsCrossQueueGraphOwnedTextureAndBufferToGraphicsCommon)
{
    FakeDevice device;
    device.EnableTimelineRetirement();
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsQueueSubmissionPlan = true;

    RenderSubmissionTracker tracker;
    ASSERT_TRUE(tracker.Initialize(&device));

    TransientResourcePool pool;
    pool.Initialize(&device, &tracker);
    pool.BeginFrame();

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RenderGraphValidationAccess::SetTransientResourcePool(graph, &pool);

    const RHITextureDesc textureDesc = RHITextureDesc::RenderTarget(
        96, 64, RHIFormat::RGBA16_FLOAT);
    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::Structured |
        RHIBufferUsage::UnorderedAccess;
    const RGTextureHandle texture = graph.CreateTexture(textureDesc);
    const RGBufferHandle buffer = graph.CreateBuffer(bufferDesc);
    FakeBuffer importedSinkBuffer(bufferDesc);
    const RGBufferHandle importedSink =
        RenderGraphValidationAccess::ImportBuffer(
            graph, &importedSinkBuffer, RHIResourceState::Common);

    struct GraphicsWriteData
    {
        RGTextureHandle texture;
        RGBufferHandle buffer;
    };
    struct ComputeReadData
    {
        RGTextureHandle texture;
        RGBufferHandle buffer;
        RGBufferHandle sink;
    };
    graph.AddPass<GraphicsWriteData>(
        "CanonicalPoolGraphicsWrite",
        RenderGraphPassType::Graphics,
        [texture, buffer](RenderGraphBuilder& builder,
                          GraphicsWriteData& data)
        {
            data.texture = builder.Write(
                texture, RHIResourceState::RenderTarget);
            data.buffer = builder.Write(
                buffer, RHIResourceState::UnorderedAccess);
        },
        [](const GraphicsWriteData&, RHICommandContext&) {});
    graph.AddPass<ComputeReadData>(
        "CanonicalPoolComputeRead",
        RenderGraphPassType::Compute,
        [texture, buffer, importedSink](RenderGraphBuilder& builder,
                                        ComputeReadData& data)
        {
            data.texture = builder.Read(
                texture,
                RHIResourceState::ShaderResource,
                RHIShaderStage::Compute);
            data.buffer = builder.Read(
                buffer,
                RHIResourceState::ShaderResource,
                RHIShaderStage::Compute);
            data.sink = builder.Write(
                importedSink, RHIResourceState::UnorderedAccess);
        },
        [](const ComputeReadData&, RHICommandContext&) {});

    RenderGraphCompileOptions options;
    options.queuePolicy = RGQueuePolicy::PreferMultiQueue;
    options.capabilities = capabilities;
    options.hasCapabilitySnapshot = true;
    options.canonicalizeTransientPoolAccess = true;
    RenderGraphCompiler compiler;
    ASSERT_TRUE(compiler.Compile(graph, options));
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    EXPECT_EQ(RenderGraph::QueueExecutionMode::MultiQueue,
              graph.GetQueueExecutionMode());

    const RenderGraph::SubmissionPlan planned = graph.GetSubmissionPlan();
    // The imported sink may require a synthetic initial Graphics release
    // before the Compute batch, so assert the topology rather than a fragile
    // absolute batch count.
    ASSERT_GE(planned.queueBatches.size(), 3u);
    ASSERT_NE(RVX_INVALID_INDEX, planned.terminalGraphicsBatchIndex);
    ASSERT_LT(planned.terminalGraphicsBatchIndex,
              planned.queueBatches.size());
    EXPECT_TRUE(planned.queueBatches[planned.terminalGraphicsBatchIndex]
                    .syntheticTerminal);

    RenderGraph::RecordedQueueSubmission recorded;
    ASSERT_TRUE(RenderGraphValidationAccess::RecordQueueSubmission(
        graph, recorded));
    ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(recorded.plan));
    ASSERT_EQ(planned.terminalGraphicsBatchIndex,
              recorded.plan.terminalGraphicsBatchIndex);
    ASSERT_LT(recorded.plan.terminalGraphicsBatchIndex,
              recorded.ownedContexts.size());

    RHITexture* const physicalTexture =
        RenderGraphValidationAccess::GetTexture(graph, texture);
    RHIBuffer* const physicalBuffer =
        RenderGraphValidationAccess::GetBuffer(graph, buffer);
    ASSERT_NE(nullptr, physicalTexture);
    ASSERT_NE(nullptr, physicalBuffer);

    const auto findBatch = [&recorded](RHICommandQueueType type)
    {
        for (uint32 index = 0;
             index < static_cast<uint32>(recorded.plan.batches.size());
             ++index)
        {
            if (recorded.plan.batches[index].queueType == type)
            {
                return index;
            }
        }
        return RVX_INVALID_INDEX;
    };
    const uint32 computeBatchIndex = findBatch(RHICommandQueueType::Compute);
    ASSERT_NE(RVX_INVALID_INDEX, computeBatchIndex);
    ASSERT_LT(computeBatchIndex, recorded.ownedContexts.size());
    const auto& computeContext = *static_cast<FakeCommandContext*>(
        recorded.ownedContexts[computeBatchIndex].Get());
    const auto& terminalContext = *static_cast<FakeCommandContext*>(
        recorded.ownedContexts[recorded.plan.terminalGraphicsBatchIndex].Get());

    const auto hasTextureOwnership = [](
                                         const FakeCommandContext& context,
                                         RHITexture* target,
                                         GPUQueueDomain before,
                                         GPUQueueDomain after)
    {
        return std::any_of(
            context.textureBarriers.begin(),
            context.textureBarriers.end(),
            [target, before, after](const RHITextureBarrier& barrier)
            {
                return barrier.texture == target && barrier.hasScopedAccess &&
                    barrier.accessBefore.domain == before &&
                    barrier.accessAfter.domain == after &&
                    barrier.stateAfter == RHIResourceState::Common &&
                    HasDependencyKind(
                        barrier.dependencyKind,
                        RHIDependencyKind::Ownership);
            });
    };
    const auto hasBufferOwnership = [](
                                        const FakeCommandContext& context,
                                        RHIBuffer* target,
                                        GPUQueueDomain before,
                                        GPUQueueDomain after)
    {
        return std::any_of(
            context.bufferBarriers.begin(),
            context.bufferBarriers.end(),
            [target, before, after](const RHIBufferBarrier& barrier)
            {
                return barrier.buffer == target && barrier.hasScopedAccess &&
                    barrier.accessBefore.domain == before &&
                    barrier.accessAfter.domain == after &&
                    barrier.stateAfter == RHIResourceState::Common &&
                    HasDependencyKind(
                        barrier.dependencyKind,
                        RHIDependencyKind::Ownership);
            });
    };

    // The Compute context owns the release; the terminal Graphics context
    // records the matching acquire. Both graph-owned resources must cross the
    // deterministic pool boundary, despite having no explicit export state.
    EXPECT_TRUE(hasTextureOwnership(
        computeContext,
        physicalTexture,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Graphics));
    EXPECT_TRUE(hasBufferOwnership(
        computeContext,
        physicalBuffer,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Graphics));
    EXPECT_TRUE(hasTextureOwnership(
        terminalContext,
        physicalTexture,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Graphics));
    EXPECT_TRUE(hasBufferOwnership(
        terminalContext,
        physicalBuffer,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Graphics));

    RHICommandContext* const terminalSubmissionContext =
        recorded.ownedContexts[recorded.plan.terminalGraphicsBatchIndex].Get();
    const GPUCompletionPoint submitted = tracker.Submit(
        terminalSubmissionContext);
    ASSERT_EQ(GPUQueueDomain::Graphics, submitted.domain);
    ASSERT_NE(0u, submitted.value);

    RenderGraphExecution execution = RenderGraphValidationAccess::TakeExecution(
        graph, std::move(recorded));
    ASSERT_TRUE(execution);
    GPUCompletionToken completion;
    ASSERT_TRUE(InsertGPUCompletionPoint(completion, submitted));
    ASSERT_TRUE(RenderGraphExecutionTestAccess::MarkAdopted(execution));
    ASSERT_TRUE(RenderGraphExecutionTestAccess::Commit(execution, completion));
    ASSERT_TRUE(execution.Retire());
    pool.EndFrame();

    pool.BeginFrame();
    TransientTextureLease reusedTexture = pool.AcquireTextureLease(textureDesc);
    TransientBufferLease reusedBuffer = pool.AcquireBufferLease(bufferDesc);
    ASSERT_TRUE(reusedTexture);
    ASSERT_TRUE(reusedBuffer);
    EXPECT_TRUE(reusedTexture.reused);
    EXPECT_TRUE(reusedBuffer.reused);
    EXPECT_EQ(physicalTexture, reusedTexture.texture);
    EXPECT_EQ(physicalBuffer, reusedBuffer.buffer);
    EXPECT_EQ(RHIResourceState::Common,
              ProjectRHIResourceState(
                  reusedTexture.accessSnapshot.uniformAccess));
    EXPECT_EQ(GPUQueueDomain::Graphics,
              reusedTexture.accessSnapshot.uniformAccess.domain);
    EXPECT_EQ(RHIResourceState::Common,
              ProjectRHIResourceState(
                  reusedBuffer.accessSnapshot.uniformAccess));
    EXPECT_EQ(GPUQueueDomain::Graphics,
              reusedBuffer.accessSnapshot.uniformAccess.domain);
    ASSERT_TRUE(reusedTexture.AbortUnsubmitted());
    ASSERT_TRUE(reusedBuffer.AbortUnsubmitted());
    pool.EndFrame();
    pool.Shutdown();
    tracker.Shutdown();
}

TEST(RenderGraphValidation,
     ComputeDiscardHdrCompositeReusesCompletedCommonSlotsAndEvictsOldSrvExports)
{
    FakeDevice device;
    device.EnableTimelineRetirement();
    device.MutableCapabilities().supportsQueueSubmissionPlan = true;
    RenderSubmissionTracker tracker;
    ASSERT_TRUE(tracker.Initialize(&device));
    TransientResourcePool pool;
    pool.Initialize(&device, &tracker, nullptr, 2U);

    RenderGraphCompileOptions options;
    options.queuePolicy = RGQueuePolicy::PreferMultiQueue;
    options.capabilities = device.MutableCapabilities();
    options.hasCapabilitySnapshot = true;
    options.canonicalizeTransientPoolAccess = true;
    RenderGraphCompiler compiler;
    const RHITextureDesc desc = RHITextureDesc::Texture2D(
        2560, 1440, RHIFormat::RGBA16_FLOAT,
        RHITextureUsage::RenderTarget | RHITextureUsage::ShaderResource |
            RHITextureUsage::UnorderedAccess);
    RHIBufferDesc sinkDesc;
    sinkDesc.size = 256;
    sinkDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
    std::array<RHIBufferRef, 2> sinks{
        device.CreateBuffer(sinkDesc), device.CreateBuffer(sinkDesc)};
    std::array<RenderGraphExecution, 2> executions;
    std::array<GPUCompletionPoint, 2> points{};
    std::array<RHITexture*, 2> slots{};
    struct Data
    {
        RGTextureHandle hdr;
        RGBufferHandle sink;
    };

    // The first pair models old explicit SRV exports. Subsequent frames
    // consume the HDR result in Graphics and return it to Graphics/Common.
    for (uint32 frame = 0; frame < 10; ++frame)
    {
        SCOPED_TRACE(frame);
        const uint32 slot = frame % 2;
        if (frame >= 2)
        {
            ASSERT_TRUE(device.queuePlanFence);
            device.queuePlanFence->Signal(points[slot].value);
            ASSERT_EQ(tracker.Query(points[slot]), GPUCompletionStatus::Completed);
            ASSERT_TRUE(executions[slot].Retire());
        }
        if (frame != 0)
            ASSERT_EQ(tracker.Query(points[1 - slot]), GPUCompletionStatus::Pending);

        pool.BeginFrame();
        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &device);
        RenderGraphValidationAccess::SetTransientResourcePool(graph, &pool);
        const RGTextureHandle hdr = graph.CreateTexture(desc);
        const RGBufferHandle sink = RenderGraphValidationAccess::ImportBuffer(
            graph, sinks[slot].Get(), RHIResourceState::Common);
        graph.AddPass<Data>(
            "ComputeDiscardHdr", RenderGraphPassType::Compute,
            [hdr](RenderGraphBuilder& builder, Data& data)
            {
                data.hdr = builder.Write(hdr, MakeRGAccessDesc(
                    RHIResourceState::UnorderedAccess, RHIShaderStage::Compute,
                    RHIDiscardIntent::Discard));
            },
            [](const Data&, RHICommandContext&) {});
        graph.AddPass<Data>(
            "ConsumeHdr", RenderGraphPassType::Graphics,
            [hdr, sink](RenderGraphBuilder& builder, Data& data)
            {
                data.hdr = builder.Read(hdr, RHIResourceState::ShaderResource,
                                        RHIShaderStage::Pixel);
                data.sink = builder.Write(sink, RHIResourceState::UnorderedAccess);
            },
            [](const Data&, RHICommandContext&) {});
        const auto terminal = frame < 2 ? RHIResourceState::ShaderResource
                                        : RHIResourceState::Common;
        graph.SetExportState(hdr, terminal);
        graph.SetExportState(sink, RHIResourceState::Common);
        ASSERT_TRUE(compiler.Compile(graph, options));
        ASSERT_EQ(graph.GetQueueExecutionMode(), RenderGraph::QueueExecutionMode::MultiQueue);
        RenderGraph::RecordedQueueSubmission recorded;
        ASSERT_TRUE(RenderGraphValidationAccess::RecordQueueSubmission(graph, recorded));
        ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(recorded.plan));
        RHITexture* const physical = RenderGraphValidationAccess::GetTexture(graph, hdr);
        ASSERT_NE(physical, nullptr);
        const auto access = graph.GetRealizedAccess(hdr);
        EXPECT_TRUE(access.subresourceOverrides.empty());
        EXPECT_EQ(access.uniformAccess.domain, GPUQueueDomain::Graphics);
        EXPECT_EQ(ProjectRHIResourceState(access.uniformAccess), terminal);
        if (frame != 0)
            EXPECT_NE(physical, slots[1 - slot]);
        if (frame == 2 || frame == 3)
            EXPECT_NE(physical, slots[slot]);
        if (frame >= 4)
            EXPECT_EQ(physical, slots[slot]);
        slots[slot] = physical;

        points[slot] = tracker.Submit(recorded.plan);
        ASSERT_NE(points[slot].value, 0U);
        GPUCompletionToken token;
        ASSERT_TRUE(InsertGPUCompletionPoint(token, points[slot]));
        executions[slot] = RenderGraphValidationAccess::TakeExecution(graph, std::move(recorded));
        ASSERT_TRUE(RenderGraphExecutionTestAccess::MarkAdopted(executions[slot]));
        ASSERT_TRUE(RenderGraphExecutionTestAccess::Commit(executions[slot], token));
        pool.EvictUnused(3U);
        pool.EndFrame();
        EXPECT_EQ(device.createTextureCount, frame < 2 ? 2U : 4U);
        EXPECT_EQ(pool.GetStats().textureMisses, frame == 0 || frame == 2 ? 1U : 0U);
        if (frame >= 4)
            EXPECT_EQ(pool.GetStats().texturePoolSize, 2U);
    }

    device.queuePlanFence->Signal(device.lastQueuePlanFenceValue);
    for (uint32 slot = 0; slot < 2; ++slot)
    {
        ASSERT_EQ(tracker.Query(points[slot]), GPUCompletionStatus::Completed);
        ASSERT_TRUE(executions[slot].Retire());
    }
    pool.Shutdown();
    tracker.Shutdown();
}

TEST(RenderGraphValidation,
     CanonicalTransientPoolAccessTransitionsAllGraphicsTerminalBatchToCommon)
{
    FakeDevice device;
    auto& capabilities = device.MutableCapabilities();
    capabilities.supportsAsyncCompute = true;
    capabilities.supportsDefaultQueueFenceSignal = true;
    capabilities.supportsQueueSubmissionPlan = true;
    capabilities.queueTopology.logicalQueueDomains = {
        GPUQueueDomain::Graphics,
        GPUQueueDomain::Compute,
        GPUQueueDomain::Copy};
    capabilities.queueTopology.activeDomainCount = 3;

    TransientResourcePool pool;
    pool.Initialize(&device);
    pool.BeginFrame();

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    RenderGraphValidationAccess::SetTransientResourcePool(graph, &pool);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::Structured |
        RHIBufferUsage::UnorderedAccess;
    const RGBufferHandle buffer = graph.CreateBuffer(bufferDesc);
    FakeBuffer importedSinkBuffer(bufferDesc);
    const RGBufferHandle importedSink =
        RenderGraphValidationAccess::ImportBuffer(
            graph, &importedSinkBuffer, RHIResourceState::Common);
    struct GraphicsWriteData
    {
        RGBufferHandle buffer;
        RGBufferHandle sink;
    };
    graph.AddPass<GraphicsWriteData>(
        "CanonicalPoolAllGraphicsWrite",
        RenderGraphPassType::Graphics,
        [buffer, importedSink](RenderGraphBuilder& builder,
                               GraphicsWriteData& data)
        {
            data.buffer = builder.Write(
                buffer, RHIResourceState::UnorderedAccess);
            data.sink = builder.Write(
                importedSink, RHIResourceState::UnorderedAccess);
        },
        [](const GraphicsWriteData&, RHICommandContext&) {});

    RenderGraphCompileOptions options;
    options.queuePolicy = RGQueuePolicy::PreferMultiQueue;
    options.capabilities = capabilities;
    options.hasCapabilitySnapshot = true;
    options.canonicalizeTransientPoolAccess = true;
    RenderGraphCompiler compiler;
    ASSERT_TRUE(compiler.Compile(graph, options));
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    EXPECT_EQ(RenderGraph::QueueExecutionMode::GraphicsOnly,
              graph.GetQueueExecutionMode());

    const RenderGraph::SubmissionPlan planned = graph.GetSubmissionPlan();
    ASSERT_EQ(1u, planned.queueBatches.size());
    ASSERT_EQ(0u, planned.terminalGraphicsBatchIndex);
    EXPECT_FALSE(planned.queueBatches[0].syntheticTerminal);

    FakeCommandContext terminalContext;
    RenderGraphValidationAccess::Execute(graph, terminalContext);
    RHIBuffer* const physicalBuffer =
        RenderGraphValidationAccess::GetBuffer(graph, buffer);
    ASSERT_NE(nullptr, physicalBuffer);
    EXPECT_TRUE(std::any_of(
        terminalContext.bufferBarriers.begin(),
        terminalContext.bufferBarriers.end(),
        [physicalBuffer](const RHIBufferBarrier& barrier)
        {
            return barrier.buffer == physicalBuffer && barrier.hasScopedAccess &&
                barrier.stateAfter == RHIResourceState::Common &&
                barrier.accessAfter.domain == GPUQueueDomain::Graphics &&
                !HasDependencyKind(
                    barrier.dependencyKind,
                    RHIDependencyKind::Ownership);
        }));

    RenderGraphExecution execution = RenderGraphValidationAccess::TakeExecution(
        graph);
    ASSERT_TRUE(execution);
    ASSERT_TRUE(execution.AbortUnsubmitted());
    pool.EndFrame();
    pool.Shutdown();
}

TEST(RenderGraphValidation,
     CanonicalTransientPoolAccessDoesNotOverrideExplicitImportedOrAliasedContracts)
{
    const auto configureMultiQueueCapabilities = [](FakeDevice& device)
    {
        auto& capabilities = device.MutableCapabilities();
        capabilities.supportsAsyncCompute = true;
        capabilities.supportsDefaultQueueFenceSignal = true;
        capabilities.supportsQueueSubmissionPlan = true;
        capabilities.queueTopology.logicalQueueDomains = {
            GPUQueueDomain::Graphics,
            GPUQueueDomain::Compute,
            GPUQueueDomain::Copy};
        capabilities.queueTopology.activeDomainCount = 3;
    };

    // An explicit public export is the resource's terminal contract. The
    // private pool canonicalization must not replace it with Common.
    {
        FakeDevice device;
        configureMultiQueueCapabilities(device);
        TransientResourcePool pool;
        pool.Initialize(&device);
        pool.BeginFrame();

        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &device);
        RenderGraphValidationAccess::SetTransientResourcePool(graph, &pool);
        RHIBufferDesc bufferDesc;
        bufferDesc.size = 512;
        bufferDesc.usage = RHIBufferUsage::Structured |
            RHIBufferUsage::UnorderedAccess;
        const RGBufferHandle exported = graph.CreateBuffer(bufferDesc);
        struct Data { RGBufferHandle buffer; };
        graph.AddPass<Data>(
            "CanonicalPoolExplicitExport",
            RenderGraphPassType::Graphics,
            [exported](RenderGraphBuilder& builder, Data& data)
            {
                data.buffer = builder.Write(
                    exported, RHIResourceState::UnorderedAccess);
            },
            [](const Data&, RHICommandContext&) {});
        graph.SetExportState(exported, RHIResourceState::ShaderResource);

        RenderGraphCompileOptions options;
        options.queuePolicy = RGQueuePolicy::PreferMultiQueue;
        options.capabilities = device.MutableCapabilities();
        options.hasCapabilitySnapshot = true;
        options.canonicalizeTransientPoolAccess = true;
        RenderGraphCompiler compiler;
        ASSERT_TRUE(compiler.Compile(graph, options));

        FakeCommandContext terminalContext;
        RenderGraphValidationAccess::Execute(graph, terminalContext);
        RHIBuffer* const physicalBuffer =
            RenderGraphValidationAccess::GetBuffer(graph, exported);
        ASSERT_NE(nullptr, physicalBuffer);
        EXPECT_TRUE(std::any_of(
            terminalContext.bufferBarriers.begin(),
            terminalContext.bufferBarriers.end(),
            [physicalBuffer](const RHIBufferBarrier& barrier)
            {
                return barrier.buffer == physicalBuffer &&
                    barrier.stateAfter == RHIResourceState::ShaderResource &&
                    barrier.accessAfter.domain == GPUQueueDomain::Graphics;
            }));
        EXPECT_FALSE(std::any_of(
            terminalContext.bufferBarriers.begin(),
            terminalContext.bufferBarriers.end(),
            [physicalBuffer](const RHIBufferBarrier& barrier)
            {
                return barrier.buffer == physicalBuffer &&
                    barrier.stateAfter == RHIResourceState::Common;
            }));

        RenderGraphExecution execution =
            RenderGraphValidationAccess::TakeExecution(graph);
        ASSERT_TRUE(execution.AbortUnsubmitted());
        pool.EndFrame();
        pool.Shutdown();
    }

    // Imported resources retain their caller-owned terminal state. They must
    // never receive a synthetic Common transition from a pool-only option.
    {
        FakeDevice device;
        configureMultiQueueCapabilities(device);
        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &device);
        RHIBufferDesc bufferDesc;
        bufferDesc.size = 512;
        bufferDesc.usage = RHIBufferUsage::Structured |
            RHIBufferUsage::UnorderedAccess;
        FakeBuffer importedBuffer(bufferDesc);
        const RGBufferHandle imported =
            RenderGraphValidationAccess::ImportBuffer(
                graph, &importedBuffer, RHIResourceState::Common);
        struct Data { RGBufferHandle buffer; };
        graph.AddPass<Data>(
            "CanonicalPoolImported",
            RenderGraphPassType::Graphics,
            [imported](RenderGraphBuilder& builder, Data& data)
            {
                data.buffer = builder.Write(
                    imported, RHIResourceState::UnorderedAccess);
            },
            [](const Data&, RHICommandContext&) {});

        RenderGraphCompileOptions options;
        options.queuePolicy = RGQueuePolicy::PreferMultiQueue;
        options.capabilities = device.MutableCapabilities();
        options.hasCapabilitySnapshot = true;
        options.canonicalizeTransientPoolAccess = true;
        RenderGraphCompiler compiler;
        ASSERT_TRUE(compiler.Compile(graph, options));

        FakeCommandContext terminalContext;
        RenderGraphValidationAccess::Execute(graph, terminalContext);
        EXPECT_FALSE(std::any_of(
            terminalContext.bufferBarriers.begin(),
            terminalContext.bufferBarriers.end(),
            [&importedBuffer](const RHIBufferBarrier& barrier)
            {
                return barrier.buffer == &importedBuffer &&
                    barrier.stateAfter == RHIResourceState::Common;
            }));

        RenderGraphExecution execution =
            RenderGraphValidationAccess::TakeExecution(graph);
        ASSERT_TRUE(execution.AbortUnsubmitted());
    }

    // Aliased graph-owned resources have a placed-resource lifetime contract,
    // so canonical pool access is deliberately disabled even when requested.
    {
        FakeDevice device;
        configureMultiQueueCapabilities(device);
        device.MutableCapabilities().supportsExplicitAliasingBarriers = true;
        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &device);
        RHIBufferDesc transientDesc;
        transientDesc.size = 512;
        transientDesc.usage = RHIBufferUsage::Structured |
            RHIBufferUsage::UnorderedAccess;
        const RGBufferHandle aliased = graph.CreateBuffer(transientDesc);
        FakeBuffer importedSink(transientDesc);
        const RGBufferHandle sink =
            RenderGraphValidationAccess::ImportBuffer(
                graph, &importedSink, RHIResourceState::Common);
        struct GraphicsData { RGBufferHandle buffer; };
        struct ComputeData
        {
            RGBufferHandle input;
            RGBufferHandle sink;
        };
        graph.AddPass<GraphicsData>(
            "CanonicalPoolAliasedGraphics",
            RenderGraphPassType::Graphics,
            [aliased](RenderGraphBuilder& builder, GraphicsData& data)
            {
                data.buffer = builder.Write(
                    aliased, RHIResourceState::UnorderedAccess);
            },
            [](const GraphicsData&, RHICommandContext&) {});
        graph.AddPass<ComputeData>(
            "CanonicalPoolAliasedCompute",
            RenderGraphPassType::Compute,
            [aliased, sink](RenderGraphBuilder& builder, ComputeData& data)
            {
                data.input = builder.Read(
                    aliased,
                    RHIResourceState::ShaderResource,
                    RHIShaderStage::Compute);
                data.sink = builder.Write(
                    sink, RHIResourceState::UnorderedAccess);
            },
            [](const ComputeData&, RHICommandContext&) {});

        RenderGraphCompileOptions options;
        options.queuePolicy = RGQueuePolicy::PreferMultiQueue;
        options.capabilities = device.MutableCapabilities();
        options.hasCapabilitySnapshot = true;
        options.enableMemoryAliasing = true;
        options.canonicalizeTransientPoolAccess = true;
        RenderGraphCompiler compiler;
        ASSERT_TRUE(compiler.Compile(graph, options));

        RenderGraph::RecordedQueueSubmission recorded;
        ASSERT_TRUE(RenderGraphValidationAccess::RecordQueueSubmission(
            graph, recorded));
        RHIBuffer* const physicalAliased =
            RenderGraphValidationAccess::GetBuffer(graph, aliased);
        ASSERT_NE(nullptr, physicalAliased);
        EXPECT_TRUE(std::none_of(
            recorded.ownedContexts.begin(),
            recorded.ownedContexts.end(),
            [physicalAliased](const RHICommandContextRef& context)
            {
                const auto& fake = *static_cast<FakeCommandContext*>(context.Get());
                return std::any_of(
                    fake.bufferBarriers.begin(),
                    fake.bufferBarriers.end(),
                    [physicalAliased](const RHIBufferBarrier& barrier)
                    {
                        return barrier.buffer == physicalAliased &&
                            barrier.stateAfter == RHIResourceState::Common;
                    });
            }));

        RenderGraphExecution execution =
            RenderGraphValidationAccess::TakeExecution(graph, std::move(recorded));
        ASSERT_TRUE(execution.AbortUnsubmitted());
    }
}

TEST(RenderGraphValidation,
     ScopedAccessReplayAdvancesAfterLayeredTextureWriteForMultiQueueAndGraphicsOnly)
{
    struct LayerWriteData
    {
        RGTextureHandle layer;
    };
    struct WholeReadData
    {
        RGTextureHandle texture;
        RGBufferHandle completion;
    };
    struct FinalReadData
    {
        RGTextureHandle texture;
        RGBufferHandle completion;
        RGTextureHandle output;
    };

    const auto addLayeredReplayChain = [](RenderGraph& graph,
                                          uint32& callbackCount)
    {
        RHITextureDesc layeredDesc = RHITextureDesc::RenderTarget(
            64, 64, RHIFormat::RGBA8_UNORM);
        layeredDesc.arraySize = 2;
        layeredDesc.debugName = "ScopedAccessReplay.Layered";
        const RGTextureHandle layered = graph.CreateTexture(layeredDesc);

        RHITextureDesc outputDesc = RHITextureDesc::RenderTarget(
            64, 64, RHIFormat::RGBA8_UNORM);
        outputDesc.debugName = "ScopedAccessReplay.Output";
        const RGTextureHandle output = graph.CreateTexture(outputDesc);

        RHIBufferDesc completionDesc;
        completionDesc.size = 64;
        completionDesc.usage = RHIBufferUsage::Structured |
            RHIBufferUsage::UnorderedAccess;
        completionDesc.debugName = "ScopedAccessReplay.Completion";
        const RGBufferHandle completion = graph.CreateBuffer(completionDesc);

        RGTextureHandle layer = layered;
        layer.hasSubresourceRange = true;
        layer.subresourceRange = {
            0, 1, 1, 1, RHITextureAspect::Color};

        graph.AddPass<LayerWriteData>(
            "ScopedAccessReplayLayeredWrite",
            RenderGraphPassType::Graphics,
            [layer](RenderGraphBuilder& builder, LayerWriteData& data)
            {
                data.layer = builder.Write(
                    layer, RHIResourceState::RenderTarget);
            },
            [&callbackCount](const LayerWriteData&, RHICommandContext&)
            {
                ++callbackCount;
            });
        graph.AddPass<WholeReadData>(
            "ScopedAccessReplayWholeComputeRead",
            RenderGraphPassType::Compute,
            [layered, completion](RenderGraphBuilder& builder,
                                  WholeReadData& data)
            {
                data.texture = builder.Read(
                    layered,
                    RHIResourceState::ShaderResource,
                    RHIShaderStage::Compute);
                data.completion = builder.Write(
                    completion, RHIResourceState::UnorderedAccess);
            },
            [&callbackCount](const WholeReadData&, RHICommandContext&)
            {
                ++callbackCount;
            });
        graph.AddPass<FinalReadData>(
            "ScopedAccessReplayWholeGraphicsRead",
            RenderGraphPassType::Graphics,
            [layered, completion, output](RenderGraphBuilder& builder,
                                          FinalReadData& data)
            {
                data.texture = builder.Read(
                    layered,
                    RHIResourceState::ShaderResource,
                    RHIShaderStage::Pixel);
                data.completion = builder.Read(
                    completion,
                    RHIResourceState::ShaderResource,
                    RHIShaderStage::Pixel);
                data.output = builder.Write(
                    output, RHIResourceState::RenderTarget);
            },
            [&callbackCount](const FinalReadData&, RHICommandContext&)
            {
                ++callbackCount;
            });
        graph.SetExportState(output, RHIResourceState::ShaderResource);
    };

    {
        FakeDevice device;
        auto& capabilities = device.MutableCapabilities();
        capabilities.supportsAsyncCompute = true;
        capabilities.supportsDefaultQueueFenceSignal = true;
        capabilities.supportsQueueSubmissionPlan = true;
        capabilities.queueTopology.logicalQueueDomains = {
            GPUQueueDomain::Graphics,
            GPUQueueDomain::Compute,
            GPUQueueDomain::Copy};
        capabilities.queueTopology.activeDomainCount = 3;

        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &device);
        ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(
            graph, RenderGraph::QueueExecutionMode::MultiQueue));
        uint32 callbackCount = 0;
        addLayeredReplayChain(graph, callbackCount);
        RenderGraphValidationAccess::Compile(graph);
        ASSERT_TRUE(graph.GetCompileStats().compileValid);
        EXPECT_EQ(RenderGraph::QueueExecutionMode::MultiQueue,
                  graph.GetQueueExecutionMode());

        RenderGraph::RecordedQueueSubmission recorded;
        ASSERT_TRUE(RenderGraphValidationAccess::RecordQueueSubmission(
            graph, recorded));
        EXPECT_EQ(3u, callbackCount);
        EXPECT_EQ(0u, graph.GetCompileStats().accessSnapshotMismatchCount);

        RenderGraphExecution execution =
            RenderGraphValidationAccess::TakeExecution(graph, std::move(recorded));
        ASSERT_TRUE(execution.AbortUnsubmitted());
    }

    {
        FakeDevice device;
        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &device);
        EXPECT_EQ(RenderGraph::QueueExecutionMode::GraphicsOnly,
                  graph.GetQueueExecutionMode());
        uint32 callbackCount = 0;
        addLayeredReplayChain(graph, callbackCount);
        RenderGraphValidationAccess::Compile(graph);
        ASSERT_TRUE(graph.GetCompileStats().compileValid);

        FakeCommandContext context;
        RenderGraphValidationAccess::Execute(graph, context);
        EXPECT_EQ(3u, callbackCount);
        EXPECT_EQ(0u, graph.GetCompileStats().accessSnapshotMismatchCount);

        RenderGraphExecution execution =
            RenderGraphValidationAccess::TakeExecution(graph);
        ASSERT_TRUE(execution.AbortUnsubmitted());
    }
}

TEST(RenderGraphValidation, QueuePlanPreservesTopologicalOrderInsideEachBatch)
{
    using Queue = RenderGraph::DiagnosticExecutionQueue;
    using Sync = RenderGraph::DiagnosticSyncReason;
    using Mode = RenderGraph::QueueExecutionMode;
    for (const bool aliasCompute : {false, true})
    {
        SCOPED_TRACE(aliasCompute);
        FakeDevice device;
        auto& caps = device.MutableCapabilities();
        caps.supportsAsyncCompute = true;
        caps.supportsDefaultQueueFenceSignal = true;
        caps.supportsQueueSubmissionPlan = true;
        caps.queueTopology.completionMode = RHIQueueCompletionMode::NativeTimeline;
        caps.queueTopology.logicalQueueDomains = {
            GPUQueueDomain::Graphics,
            aliasCompute ? GPUQueueDomain::Graphics : GPUQueueDomain::Compute,
            GPUQueueDomain::Graphics};
        caps.queueTopology.activeDomainCount = aliasCompute ? 1U : 2U;
        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &device);
        std::array<RGBufferHandle, 8> outputs;

        const auto add = [&](uint32 index, RenderGraphPassType type,
                             uint32 parent = RVX_INVALID_INDEX)
        {
            RHIBufferDesc desc;
            desc.size = 256;
            desc.stride = sizeof(uint32);
            desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
            const auto output = graph.CreateBuffer(desc);
            const auto name = "QueuePlanOrder" + std::to_string(index);
            const auto stage = type == RenderGraphPassType::Compute
                ? RHIShaderStage::Compute : RHIShaderStage::AllGraphics;
            graph.AddPass<RGBufferHandle>(
                name.c_str(), type,
                [&, parent, output, stage](RenderGraphBuilder& builder, RGBufferHandle& data)
                {
                    if (parent != RVX_INVALID_INDEX)
                        builder.Read(outputs[parent], stage);
                    data = builder.Write(output,
                        MakeRGAccessDesc(RHIResourceState::UnorderedAccess, stage));
                },
                [](const RGBufferHandle&, RHICommandContext&) {});
            outputs[index] = output;
        };

        add(0, RenderGraphPassType::Compute);
        add(1, RenderGraphPassType::Graphics);  // Unused branch.
        add(2, RenderGraphPassType::Graphics);
        add(3, RenderGraphPassType::Graphics, 2);
        add(4, RenderGraphPassType::Graphics, 0);
        add(5, RenderGraphPassType::Compute);
        add(6, RenderGraphPassType::Compute, 5);
        add(7, RenderGraphPassType::Graphics, 3);
        for (const uint32 leaf : {4U, 6U, 7U})
            graph.SetExportState(outputs[leaf], RHIResourceState::ShaderResource);

        RenderGraphCompileOptions options;
        options.queuePolicy = RGQueuePolicy::PreferMultiQueue;
        options.capabilities = caps;
        options.hasCapabilitySnapshot = true;
        RenderGraphValidationAccess::Compile(graph, options);
        ASSERT_TRUE(graph.GetCompileStats().compileValid);
        ASSERT_EQ(graph.GetCompileStats().totalPasses, 8U);
        ASSERT_EQ(graph.GetCompileStats().culledPasses, 1U);
        EXPECT_EQ(graph.GetQueueExecutionMode(), aliasCompute ? Mode::GraphicsOnly : Mode::MultiQueue);

        const auto diagnostics = graph.GetDiagnostics();
        ASSERT_EQ(diagnostics.passes.size(), 8U);
        EXPECT_TRUE(diagnostics.passes[1].culled);
        // Roots 0 and 2 make passes 4 and 3 ready in that order. Sorting
        // within a queue batch by pass index would reverse the two passes.
        EXPECT_EQ(diagnostics.executionOrder, (std::vector<uint32>{0, 2, 5, 4, 3, 6, 7}));

        const auto plan = graph.GetSubmissionPlan();
        ASSERT_EQ(plan.queueBatches.size(), aliasCompute ? 3U : 6U);
        EXPECT_EQ(plan.queueBatchCount, plan.queueBatches.size());
        EXPECT_EQ(plan.dependencyLevelCount, aliasCompute ? 3U : 4U);
        EXPECT_EQ(plan.asyncOverlapCandidateLevelCount, aliasCompute ? 0U : 2U);
        EXPECT_EQ(plan.computeBatchCount, aliasCompute ? 0U : 2U);
        EXPECT_EQ(plan.copyBatchCount, 0U);
        EXPECT_EQ(plan.terminalGraphicsBatchIndex, plan.queueBatchCount - 1U);

        const auto expectBatch = [&](uint32 index, uint32 level, Queue queue,
                                     std::vector<uint32> passes,
                                     std::vector<uint32> prerequisites,
                                     std::vector<uint32> waits = {},
                                     bool terminal = false)
        {
            SCOPED_TRACE(index);
            const auto& batch = plan.queueBatches[index];
            EXPECT_EQ(batch.batchIndex, index);
            EXPECT_EQ(batch.dependencyLevel, level);
            EXPECT_EQ(batch.queue, queue);
            EXPECT_EQ(batch.passIndices, passes);
            EXPECT_EQ(batch.prerequisiteBatchIndices, prerequisites);
            EXPECT_EQ(batch.prerequisiteSyncIndices, waits);
            EXPECT_FALSE(batch.syntheticInitialRelease);
            EXPECT_EQ(batch.syntheticTerminal, terminal);
        };

        if (aliasCompute)
        {
            expectBatch(0, 0, Queue::Graphics, {0, 2, 5}, {});
            expectBatch(1, 1, Queue::Graphics, {4, 3, 6}, {0});
            expectBatch(2, 2, Queue::Graphics, {7}, {1});
            EXPECT_TRUE(plan.queueSyncs.empty());
            EXPECT_EQ(plan.crossQueueSyncCount, 0U);
            continue;
        }
        expectBatch(0, 0, Queue::Graphics, {2}, {});
        expectBatch(1, 0, Queue::Compute, {0, 5}, {});
        expectBatch(2, 1, Queue::Graphics, {4, 3}, {1, 0}, {0});
        expectBatch(3, 1, Queue::Compute, {6}, {1});
        expectBatch(4, 2, Queue::Graphics, {7}, {2});
        expectBatch(5, 3, Queue::Graphics, {}, {3, 4}, {1}, true);

        ASSERT_EQ(plan.queueSyncs.size(), 2U);
        EXPECT_EQ(plan.queueSyncCount, 2U);
        EXPECT_EQ(plan.crossQueueSyncCount, 1U);
        const auto expectSync = [&](uint32 index, uint32 source, uint32 target,
                                    uint32 producer, uint32 consumer, Sync reason)
        {
            SCOPED_TRACE(index);
            const auto& sync = plan.queueSyncs[index];
            EXPECT_EQ(sync.syncIndex, index);
            EXPECT_EQ(sync.sourceBatchIndex, source);
            EXPECT_EQ(sync.targetBatchIndex, target);
            EXPECT_EQ(sync.sourceQueue, Queue::Compute);
            EXPECT_EQ(sync.targetQueue, Queue::Graphics);
            EXPECT_EQ(sync.sourcePassIndex, producer);
            EXPECT_EQ(sync.targetPassIndex, consumer);
            EXPECT_EQ(sync.reason, reason);
        };
        expectSync(0, 1, 2, 0, 4, Sync::CrossQueueDependency);
        expectSync(1, 3, 5, 6, RVX_INVALID_INDEX, Sync::FinalQueueJoin);
    }
}

TEST(RenderGraphValidation, EmptyAndFullyCulledQueuePlansHaveNoSubmission)
{
    for (const bool addUnusedPass : {false, true})
    {
        SCOPED_TRACE(addUnusedPass);
        RenderGraph graph;
        if (addUnusedPass)
        {
            const auto target = graph.CreateTexture(
                RHITextureDesc::RenderTarget(16, 16, RHIFormat::RGBA8_UNORM));
            graph.AddPass<SimplePassData>(
                "UnusedOnly", RenderGraphPassType::Graphics,
                [target](RenderGraphBuilder& builder, SimplePassData& data)
                {
                    data.colorTarget = builder.Write(target, RHIResourceState::RenderTarget);
                },
                [](const SimplePassData&, RHICommandContext&) {});
        }
        RenderGraphValidationAccess::Compile(graph);
        ASSERT_TRUE(graph.GetCompileStats().compileValid);
        EXPECT_EQ(graph.GetCompileStats().culledPasses, addUnusedPass ? 1u : 0u);
        EXPECT_TRUE(graph.GetDiagnostics().executionOrder.empty());
        const auto plan = graph.GetSubmissionPlan();
        EXPECT_TRUE(plan.queueBatches.empty());
        EXPECT_TRUE(plan.queueSyncs.empty());
        EXPECT_EQ(plan.terminalGraphicsBatchIndex, RVX_INVALID_INDEX);
        EXPECT_EQ(plan.queueBatchCount, 0u);
        EXPECT_EQ(plan.dependencyLevelCount, 0u);
        EXPECT_EQ(plan.asyncOverlapCandidateLevelCount, 0u);
        EXPECT_EQ(plan.computeBatchCount, 0u);
        EXPECT_EQ(plan.copyBatchCount, 0u);
        EXPECT_EQ(plan.queueSyncCount, 0u);
        EXPECT_EQ(plan.crossQueueSyncCount, 0u);
    }
}
