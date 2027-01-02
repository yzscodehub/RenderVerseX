#include "../Common/RenderGraphValidationAccess.h"
#include "Core/Log.h"
#include "Lighting/StaticLocalShadowCache.h"
#include "Render/Lighting/LightingFramePlan.h"
#include "Render/Lighting/LocalShadowAtlas.h"
#include "Render/Lighting/LocalShadowFramePlan.h"
#include "Render/Passes/LocalShadowPass.h"
#include "Render/Renderer/RenderScene.h"
#include "RenderContracts/RenderWorkBudget.h"
#include "Resources/RenderRetirementQueue.h"
#include "Resources/RenderSubmissionTracker.h"

#include <gtest/gtest.h>

#include <array>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <vector>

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
    using namespace RVX;

    class LogEnvironment final : public ::testing::Environment
    {
    public:
        void SetUp() override { Log::Initialize(); }
        void TearDown() override { Log::Shutdown(); }
    };

    [[maybe_unused]] const auto* const s_logEnvironment =
        ::testing::AddGlobalTestEnvironment(new LogEnvironment());

    // The same source-only execution adapter and minimal RHI surface used by
    // RenderGraphValidation. Submission and completion are separate events.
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

    class Commands final : public RHICommandContext
    {
    public:
        bool recording = false;
        bool ended = false;
        bool inPass = false;
        uint32 draws = 0;
        std::vector<uint32> layers;
        RHICommandQueueType GetQueueType() const override { return RHICommandQueueType::Graphics; }
        void Begin() override { EXPECT_FALSE(recording || ended); recording = true; }
        void End() override { EXPECT_TRUE(recording && !inPass); ended = true; recording = false; }
        void Reset() override {}
        void BeginEvent(const char*, uint32) override {}
        void EndEvent() override {}
        void SetMarker(const char*, uint32) override {}
        void BufferBarrier(const RHIBufferBarrier&) override {}
        void TextureBarrier(const RHITextureBarrier&) override {}
        void Barriers(std::span<const RHIBufferBarrier>, std::span<const RHITextureBarrier>) override {}
        void BeginBarrier(const RHIBufferBarrier&) override {}
        void BeginBarrier(const RHITextureBarrier&) override {}
        void EndBarrier(const RHIBufferBarrier&) override {}
        void EndBarrier(const RHITextureBarrier&) override {}
        void BeginRenderPass(const RHIRenderPassDesc& desc) override
        {
            EXPECT_TRUE(recording && !inPass);
            inPass = true;
            if (desc.hasDepthStencil)
            {
                auto* view = desc.depthStencilAttachment.view;
                ASSERT_NE(view, nullptr);
                EXPECT_EQ(desc.depthStencilAttachment.depthLoadOp, RHILoadOp::Clear);
                EXPECT_EQ(desc.depthStencilAttachment.depthStoreOp, RHIStoreOp::Store);
                EXPECT_EQ(view->GetSubresourceRange().arrayLayerCount, 1u);
                layers.push_back(view->GetSubresourceRange().baseArrayLayer);
            }
        }
        void EndRenderPass() override { EXPECT_TRUE(inPass); inPass = false; }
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
        void Draw(uint32, uint32, uint32, uint32) override { EXPECT_TRUE(inPass); ++draws; }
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
        void SignalFence(RHIFence*, uint64) override { ADD_FAILURE() << "Unexpected embedded signal"; }
        void WaitFence(RHIFence*, uint64) override { ADD_FAILURE() << "Unexpected embedded wait"; }
    };

    class Timeline final : public RHIFence
    {
    public:
        explicit Timeline(uint64 value) : completed(value) {}
        uint64 GetCompletedValue() const override { return completed; }
        void Signal(uint64 value) override { EXPECT_GT(value, completed); completed = value; }
        void SignalOnQueue(uint64, RHICommandQueueType) override { ADD_FAILURE() << "Unqueued signal"; }
        void Wait(uint64 value, uint64) override { EXPECT_LE(value, completed); }

    private:
        uint64 completed;
    };

    class Device final : public IRHIDevice
    {
    public:
        Device()
        {
            caps.backendType = RHIBackendType::DX12;
            caps.adapterName = "LocalShadowTimelineMock";
            caps.driverVersion = "1";
            caps.supportsComputePipeline = true;
            caps.supportsDescriptorSets = true;
            caps.supportsDynamicDescriptorOffsets = true;
            caps.maxDescriptorSets = 4;
            caps.supportsExplicitResourceBarriers = true;
            caps.supportsBufferRangeBarriers = false;
            caps.supportsDefaultQueueFenceSignal = true;
            caps.supportsExplicitQueueFenceSignal = true;
            caps.supportsAsyncCompute = true;
            caps.dx12.resourceBindingTier = 2;
            caps.queueTopology.completionMode =
                RHIQueueCompletionMode::NativeTimeline;
            caps.queueTopology.logicalQueueDomains = {
                GPUQueueDomain::Graphics,
                GPUQueueDomain::Compute,
                GPUQueueDomain::Copy};
            caps.queueTopology.activeDomainCount = 3;
        }

        RHITextureRef CreateTexture(const RHITextureDesc& desc) override
        {
            if (desc.format == RHIFormat::D32_FLOAT)
                ++atlasCreations;
            return RHITextureRef(new FakeTexture(desc));
        }
        RHITextureViewRef CreateTextureView(RHITexture* texture, const RHITextureViewDesc& desc) override
        {
            return texture ? RHITextureViewRef(new FakeTextureView(texture, desc)) : RHITextureViewRef{};
        }
        MemoryRequirements GetTextureMemoryRequirements(const RHITextureDesc& desc) override
        {
            return {uint64{desc.width} * desc.height * desc.arraySize * 4u, 65536u};
        }
        RHICommandContextRef CreateCommandContext(RHICommandQueueType type) override
        {
            if (type != RHICommandQueueType::Graphics)
                return {};
            return RHICommandContextRef(new Commands());
        }
        RHIFenceRef CreateFence(uint64 value) override { return RHIFenceRef(new Timeline(value)); }
        uint64 SubmitCommandContext(RHICommandContext* commands, RHIFence* fence) override
        {
            if (!commands || !fence || commands->GetQueueType() != RHICommandQueueType::Graphics ||
                !static_cast<Commands*>(commands)->ended)
                return 0;
            const uint64 point = ++submitted;
            pending.push_back({RHIFenceRef(fence), RHICommandContextRef(commands), point});
            return point;
        }
        void Drain()
        {
            while (!pending.empty())
            {
                pending.front().fence->Signal(pending.front().value);
                pending.pop_front();
            }
        }
        void WaitForFence(RHIFence* fence, uint64 value) override
        {
            ++waits;
            Drain();
            EXPECT_GE(fence->GetCompletedValue(), value);
        }
        void WaitIdle() override { ++waits; Drain(); }
        RHIBufferRef CreateBuffer(const RHIBufferDesc&) override { return {}; }
        RHISamplerRef CreateSampler(const RHISamplerDesc&) override { return {}; }
        RHIShaderRef CreateShader(const RHIShaderDesc&) override { return {}; }
        RHIHeapRef CreateHeap(const RHIHeapDesc&) override { return {}; }
        RHITextureRef CreatePlacedTexture(RHIHeap*, uint64, const RHITextureDesc&) override { return {}; }
        RHIBufferRef CreatePlacedBuffer(RHIHeap*, uint64, const RHIBufferDesc&) override { return {}; }
        MemoryRequirements GetBufferMemoryRequirements(const RHIBufferDesc&) override { return {}; }
        RHIDescriptorSetLayoutRef CreateDescriptorSetLayout(const RHIDescriptorSetLayoutDesc&) override { return {}; }
        RHIPipelineLayoutRef CreatePipelineLayout(const RHIPipelineLayoutDesc&) override { return {}; }
        RHIPipelineRef CreateGraphicsPipeline(const RHIGraphicsPipelineDesc&) override { return {}; }
        RHIPipelineRef CreateComputePipeline(const RHIComputePipelineDesc&) override { return {}; }
        RHIDescriptorSetRef CreateDescriptorSet(const RHIDescriptorSetDesc&) override { return {}; }
        RHIQueryPoolRef CreateQueryPool(const RHIQueryPoolDesc&) override { return {}; }
        uint64 SubmitCommandContexts(std::span<RHICommandContext* const>, RHIFence*) override { return 0; }
        RHISwapChainRef CreateSwapChain(const RHISwapChainDesc&) override { return {}; }
        void BeginFrame() override {}
        void EndFrame() override {}
        uint32 GetCurrentFrameIndex() const override { return frameIndex; }
        RHIStagingBufferRef CreateStagingBuffer(const RHIStagingBufferDesc&) override { return {}; }
        RHIRingBufferRef CreateRingBuffer(const RHIRingBufferDesc&) override { return {}; }
        RHIMemoryStats GetMemoryStats() const override { return {}; }
        void BeginResourceGroup(const char*) override {}
        void EndResourceGroup() override {}
        const RHICapabilities& GetCapabilities() const override { return caps; }
        RHIBackendType GetBackendType() const override { return RHIBackendType::DX12; }

        uint32 frameIndex = 0;
        uint32 atlasCreations = 0;
        uint32 waits = 0;

    private:
        struct Submission
        {
            RHIFenceRef fence;
            RHICommandContextRef commands;
            uint64 value;
        };
        RHICapabilities caps{};
        uint64 submitted = 0;
        std::deque<Submission> pending;
    };

    LightingLightCandidate MakeLight(
        uint64 id,
        RenderLightType type)
    {
        LightingLightCandidate light;
        light.lightId = id;
        light.type = type;
        light.priority = static_cast<uint32>(id);
        light.position = Vec3(static_cast<float>(id), 2.0f, -3.0f);
        light.direction = type == RenderLightType::Spot
            ? Vec3(0.0f, -1.0f, -1.0f)
            : Vec3(0.0f);
        light.color = Vec3(1.0f);
        light.normalizedIntensity = 8.0f;
        light.range = 20.0f;
        light.innerConeRadians = type == RenderLightType::Spot ? 0.2f : 0.0f;
        light.outerConeRadians = type == RenderLightType::Spot ? 0.4f : 0.0f;
        light.castsShadows = true;
        return light;
    }

    std::shared_ptr<const LocalShadowAtlasPlan> Plan(uint64 frame, bool point = true, bool spot = true)
    {
        LightingFramePlanRequest lightingRequest;
        lightingRequest.frameIdentity = {
            .frameSequence = frame,
            .sceneRevision = 103,
            .surfaceGeneration = 107,
            .configurationRevision = 109};
        lightingRequest.viewIdentity = {
            .sceneRuntimeId = 113,
            .cameraEntityPacked = 127,
            .subViewIndex = 0,
            .role = ViewRole::Main};
        lightingRequest.sceneLightStateHash = 131;
        lightingRequest.lightingConfigurationRevision = 137;
        lightingRequest.qualityRevision = 139;
        lightingRequest.quality = RenderQualityTier::High;
        lightingRequest.pointLightCapacity = 4;
        lightingRequest.spotLightCapacity = 4;
        lightingRequest.lightCandidates = {
            MakeLight(17, RenderLightType::Spot),
            MakeLight(19, RenderLightType::Point)};
        lightingRequest.lightCandidates[0].castsShadows = spot;
        lightingRequest.lightCandidates[1].castsShadows = point;
        const LightingFramePlanBuildResult lighting =
            LightingFramePlanBuilder{}.Build(lightingRequest);
        EXPECT_TRUE(lighting.Succeeded()) << lighting.diagnostic;

        LocalShadowFramePlanRequest localRequest;
        localRequest.atlas = {
            .pageResolution = 128,
            .pageCapacity = 8,
            .pointLightCapacity = 1,
            .spotLightCapacity = 1,
            .overflowPolicy = LocalShadowOverflowPolicy::Fail};
        localRequest.atlasGeneration = 149;
        const LocalShadowFramePlanBuildResult local =
            LocalShadowFramePlanBuilder{}.Build(lighting.plan, localRequest);
        EXPECT_TRUE(local.Succeeded()) << local.diagnostic;

        LocalShadowAtlasPlanRequest atlasRequest;
        atlasRequest.atlasGeneration = localRequest.atlasGeneration;
        atlasRequest.nearPlane = 0.1f;
        atlasRequest.fullCapacity = false;
        const LocalShadowAtlasPlanBuildResult atlas =
            LocalShadowAtlasPlanBuilder{}.Build(
                lighting.plan, local.plan, atlasRequest);
        EXPECT_TRUE(atlas.Succeeded()) << atlas.diagnostic;

        return std::make_shared<const LocalShadowAtlasPlan>(atlas.plan);
    }

    StaticLocalShadowKey Key(const RenderScene& scene, uint8 tag = 1)
    {
        StaticLocalShadowKey key;
        key.digest[0] = tag;
        key.objects = std::make_shared<const RenderScene>(scene.CaptureDrawObjects());
        return key;
    }

    // Keep the receiver live even on a cache hit. A bare read-only pass can
    // be culled. Check the realized input in the actual recording callback.
    void AddReceiver(RenderGraph& graph, IRHIDevice& device, const StaticLocalShadowBinding& binding)
    {
        struct Data { RGTextureHandle atlas; RGTextureViewHandle color; };
        auto output = device.CreateTexture(RHITextureDesc::RenderTarget(4, 4, RHIFormat::RGBA8_UNORM));
        ASSERT_TRUE(output);
        const auto target = graph.ImportTexture(output,
            MakeRHITextureAccessSnapshot(RHIResourceState::Undefined, RHIShaderStage::None,
                                         GPUQueueDomain::Graphics, RHIContentValidity::Invalid));
        ASSERT_TRUE(target.IsValid());
        graph.SetExportState(target, RHIResourceState::ShaderResource);
        graph.AddPass<Data>("StaticAtlasReceiver", RenderGraphPassType::Graphics,
            [atlas = binding.atlas, target](RenderGraphBuilder& builder, Data& data)
            {
                data.atlas = builder.Read(atlas, RHIResourceState::ShaderResource, RHIShaderStage::Pixel);
                RHITextureViewDesc view;
                view.format = RHIFormat::RGBA8_UNORM;
                view.type = RHITextureViewType::RenderTarget;
                data.color = builder.Write(builder.CreateTextureView(target, view),
                    MakeRGAccessDesc(RHIResourceState::RenderTarget, RHIShaderStage::Pixel, RHIDiscardIntent::Discard));
            },
            [expected = binding.instanceId](const Data& data, RenderGraphPassContext& context)
            {
                auto* atlas = context.GetTexture(data.atlas);
                auto* color = context.GetTextureView(data.color);
                if (!atlas || !color || atlas->GetResourceInstanceId().value != expected)
                {
                    context.MarkExecutionFailed("Receiver did not get the selected atlas");
                    return;
                }
                RHIRenderPassDesc pass;
                pass.AddColorAttachment(color, RHILoadOp::Clear, RHIStoreOp::Store).SetRenderArea(0, 0, 4, 4);
                context.Commands().BeginRenderPass(pass);
                context.Commands().EndRenderPass();
            });
    }

    enum class Outcome : uint8 { Presented, Rejected, ForeignSubmission, WrongFrame, WrongGraph };

    struct Rig
    {
        Device device;
        RenderSubmissionTracker tracker;
        RenderRetirementQueue retirement;
        std::shared_ptr<RenderWorkBudget> budget = std::make_shared<RenderWorkBudget>();
        RenderScene scene;
        std::unique_ptr<StaticLocalShadowCache> cache;
        uint32 frameSlot = 0;
        std::array<RenderGraphExecution, RVX_MAX_FRAME_COUNT> executions{};
        GPUCompletionToken token{};
        uint64 instance = 0;
        uint64 reserved = 0;
        std::array<uint64, RVX_MAX_FRAME_COUNT> owners{};

        void Initialize(uint32 slots = 1)
        {
            ASSERT_TRUE(tracker.Initialize(&device));
            ASSERT_TRUE(retirement.Initialize(&tracker));
            RenderObject caster;
            caster.entityId = 23;
            caster.visible = true;
            caster.castsShadow = true;
            scene.AddObject(caster);
            cache = std::make_unique<StaticLocalShadowCache>(device, tracker, retirement, budget, slots);
        }

        ~Rig()
        {
            // Also drain after a fatal assertion. Never abandon a submitted
            // graph or refund its budget while a queue operation is pending.
            device.Drain();
            for (auto& execution : executions)
                if (execution.GetState() == RenderGraphExecutionState::Submitted)
                    EXPECT_TRUE(execution.Retire());
            if (cache)
            {
                cache->Shutdown(false);
                cache.reset();
            }
            if (tracker.GetTopology().activeDomainCount)
                static_cast<void>(retirement.Poll());
        }

        void Complete()
        {
            ASSERT_EQ(executions[frameSlot].GetState(), RenderGraphExecutionState::Submitted);
            ASSERT_EQ(tracker.Query(token), GPUCompletionStatus::Pending);
            device.Drain();
            ASSERT_EQ(tracker.Query(token), GPUCompletionStatus::Completed);
            for (auto& execution : executions)
                if (execution.GetState() == RenderGraphExecutionState::Submitted)
                    ASSERT_TRUE(execution.Retire());
            EXPECT_EQ(retirement.Poll(), GPUCompletionStatus::Completed);
        }

        void Record(uint64 frame, const StaticLocalShadowKey& key, uint64 expectedSource,
                    Outcome outcome = Outcome::Presented, bool duplicate = false)
        {
            SCOPED_TRACE(frame);
            const auto plan = Plan(frame);
            ASSERT_EQ(plan->GetPages().size(), 7u);
            RenderGraph graph;
            RenderGraphValidationAccess::SetDevice(graph, &device);
            auto binding = cache->Acquire(graph, *plan, frame, frameSlot, key);
            ASSERT_TRUE(binding);
            const bool reuse = expectedSource != 0;
            ASSERT_EQ(binding->reused, reuse);
            EXPECT_EQ(binding->sourceFrame, expectedSource);
            EXPECT_EQ(binding->frameSequence, frame);
            EXPECT_EQ(binding->atlasGeneration, plan->GetAtlasGeneration());
            EXPECT_EQ(binding->atlasPlanIdentity, plan->GetIdentityHash());
            EXPECT_EQ(binding->layers, 7u);
            EXPECT_EQ(graph.GetImportedTextureInstanceId(binding->atlas).value, binding->instanceId);
            EXPECT_NE(binding->instanceId, 0u);
            if (reuse)
                EXPECT_EQ(binding->instanceId, owners[frameSlot]);
            owners[frameSlot] = binding->instanceId;
            instance = binding->instanceId;
            reserved = binding->reservedBytes;
            EXPECT_GE(reserved, 7ull * 128 * 128 * 4);
            if (duplicate)
            {
                EXPECT_FALSE(cache->Acquire(graph, *plan, frame, frameSlot, key));
                EXPECT_EQ(graph.GetRecordedPassCount(), 0u);
            }

            LocalShadowPass pass;
            LocalShadowPassRequest request;
            request.atlasPlan = plan;
            request.expectedAtlasPlanIdentity = plan->GetIdentityHash();
            request.expectedAtlasGeneration = plan->GetAtlasGeneration();
            request.retainedAtlas = binding;
            uint32 declarations = 0;
            request.declareCasterReads = [&declarations](RenderGraphBuilder&, const LocalShadowAtlasPage&)
            {
                ++declarations;
                return true;
            };
            request.recordCasters = [](RHICommandContext& ctx, const LocalShadowAtlasPage&,
                                       uint32& count, std::string&)
            {
                ctx.Draw(3, 1, 0, 0);
                count = 1;
                return true;
            };
            const auto output = pass.AddToGraph(graph, request);
            ASSERT_TRUE(output.IsValid()) << output.diagnostic;
            ASSERT_EQ(output.depthAtlas.index, binding->atlas.index);
            const uint32 pages = reuse ? 0u : 7u;
            EXPECT_EQ(declarations, pages);
            ASSERT_EQ(graph.GetRecordedPassCount(), pages);
            ASSERT_NO_FATAL_FAILURE(AddReceiver(graph, device, *binding));
            RenderGraphValidationAccess::Compile(graph);
            ASSERT_TRUE(graph.GetCompileStats().compileValid);
            auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
            ASSERT_TRUE(commands);
            commands->Begin();
            RenderGraphValidationAccess::Execute(graph, *commands);
            commands->End();
            ASSERT_TRUE(graph.DidPassSucceed(pages, "StaticAtlasReceiver"));
            const auto& recorded = *static_cast<Commands*>(commands.Get());
            ASSERT_EQ(recorded.layers.size(), pages);
            EXPECT_EQ(recorded.draws, pages);
            for (uint32 i = 0; i < pages; ++i)
            {
                EXPECT_EQ(recorded.layers[i], i);
                EXPECT_TRUE(graph.DidPassSucceed(i, "LocalShadowAtlasPage"));
            }
            EXPECT_EQ(graph.GetRealizedAccess(binding->atlas),
                MakeRHITextureAccessSnapshot(RHIResourceState::ShaderResource, RHIShaderStage::All,
                                             GPUQueueDomain::Graphics, RHIContentValidity::Valid));
            pass.FinalizeGraphExecution(true);
            const auto proof = pass.GetLastExecutionEvidence();
            EXPECT_EQ(proof.HasExactGpuExecution(), !reuse) << proof.diagnostic;
            EXPECT_EQ(proof.HasExactGpuReuse(), reuse) << proof.diagnostic;
            EXPECT_EQ(proof.recordedPageCount, pages);
            EXPECT_EQ(proof.casterDrawCount, pages);
            EXPECT_EQ(proof.reusedPageCount, reuse ? 7u : 0u);
            EXPECT_EQ(proof.reuseSourceFrame, expectedSource);
            EXPECT_EQ(proof.retainedBytes, reserved);
            EXPECT_EQ(proof.atlasResourceInstanceId, instance);
            if (outcome == Outcome::WrongGraph)
            {
                RenderGraph unrelated;
                cache->FinalizeGraph(unrelated, true);
            }
            else
                cache->FinalizeGraph(graph, true);
            auto& execution = executions[frameSlot];
            ASSERT_NE(execution.GetState(), RenderGraphExecutionState::Submitted);
            execution = RenderGraphValidationAccess::TakeExecution(graph);
            ASSERT_TRUE(execution);
            ASSERT_TRUE(RenderGraphExecutionTestAccess::MarkAdopted(execution));
            token = {};
            const auto point = tracker.Submit(commands.Get());
            ASSERT_EQ(point.domain, GPUQueueDomain::Graphics);
            ASSERT_GT(point.value, 0u);
            ASSERT_TRUE(InsertGPUCompletionPoint(token, point));
            ASSERT_TRUE(RenderGraphExecutionTestAccess::Commit(execution, token));
            ASSERT_EQ(tracker.Query(token), GPUCompletionStatus::Pending);
            if (outcome == Outcome::ForeignSubmission)
            {
                // This is genuinely the latest Graphics submission. It does
                // not own this graph's resources or terminal observer.
                auto unrelated = device.CreateCommandContext(RHICommandQueueType::Graphics);
                ASSERT_TRUE(unrelated);
                unrelated->Begin();
                unrelated->End();
                const auto newer = tracker.Submit(unrelated.Get());
                ASSERT_GT(newer.value, point.value);
                GPUCompletionToken other{};
                ASSERT_TRUE(InsertGPUCompletionPoint(other, newer));
                cache->NotifySubmission(other);
            }
            else
                cache->NotifySubmission(token);
            cache->FinalizePresentation(outcome == Outcome::WrongFrame ? frame + 1 : frame,
                                        outcome != Outcome::Rejected);
        }
    };

    TEST(LocalShadowPassValidation, StaticCacheAdmissionRequiresPhysicalPagesBudgetAndExactIdentity)
    {
        Rig rig;
        ASSERT_NO_FATAL_FAILURE(rig.Initialize());
        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &rig.device);
        const auto plan = Plan(101);
        const auto key = Key(rig.scene);
        const auto empty = Plan(101, false, false);
        const auto padded = Plan(101, false, true);
        ASSERT_TRUE(empty->GetPages().empty());
        ASSERT_EQ(padded->GetPages().size(), 1u);
        EXPECT_FALSE(rig.cache->Acquire(graph, *empty, 101, 0, key));
        EXPECT_FALSE(rig.cache->Acquire(graph, *padded, 101, 0, key));
        EXPECT_FALSE(rig.cache->Acquire(graph, *plan, 100, 0, key));
        EXPECT_FALSE(rig.cache->Acquire(graph, *plan, 101, 0, Key(rig.scene, 0)));
        auto detached = key;
        detached.objects.reset();
        EXPECT_FALSE(rig.cache->Acquire(graph, *plan, 101, 0, detached));
        rig.budget->SetLimits({.device = 7ull * 128 * 128 * 4 - 1u});
        EXPECT_FALSE(rig.cache->Acquire(graph, *plan, 101, 0, key));
        EXPECT_EQ(rig.budget->GetSnapshot().activeLeases, 0u);
        EXPECT_EQ(graph.GetRecordedPassCount(), 0u);
        rig.budget->SetLimits({});
        ASSERT_NO_FATAL_FAILURE(rig.Record(101, key, 0, Outcome::Presented, true));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        rig.budget->Invalidate();
        EXPECT_FALSE(rig.cache->Acquire(graph, *Plan(102), 102, 0, key));
        EXPECT_EQ(rig.budget->GetSnapshot().activeLeases, 0u);
    }

    TEST(LocalShadowPassValidation, StaticCacheWaitsForTheActualSlotAndKeepsTheDrawnSource)
    {
        Rig rig;
        ASSERT_NO_FATAL_FAILURE(rig.Initialize());
        const auto key = Key(rig.scene);
        ASSERT_NO_FATAL_FAILURE(rig.Record(101, key, 0));
        EXPECT_EQ(rig.device.atlasCreations, 1u);
        EXPECT_EQ(rig.budget->GetSnapshot().byClass[static_cast<size_t>(RenderWorkClass::Shadow)].resident,
                  rig.reserved);
        RenderGraph other;
        RenderGraphValidationAccess::SetDevice(other, &rig.device);
        EXPECT_FALSE(rig.cache->Acquire(other, *Plan(102), 102, 0, key));
        EXPECT_EQ(rig.device.waits, 0u);
        EXPECT_EQ(rig.tracker.Query(rig.token), GPUCompletionStatus::Pending);
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        // Different wrappers freeze the same scene object table.
        const auto next = Key(rig.scene);
        ASSERT_NE(next.objects.get(), key.objects.get());
        ASSERT_EQ(&next.objects->GetObjects(), &key.objects->GetObjects());
        ASSERT_NO_FATAL_FAILURE(rig.Record(102, next, 101));
        EXPECT_FALSE(rig.cache->Acquire(other, *Plan(103), 103, 0, next));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        ASSERT_NO_FATAL_FAILURE(rig.Record(103, next, 101));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        EXPECT_EQ(rig.device.atlasCreations, 1u);
        EXPECT_EQ(rig.budget->GetSnapshot().activeLeases, 1u);
        EXPECT_EQ(rig.device.waits, 0u);
    }

    TEST(LocalShadowPassValidation, StaticCacheSeparatesDigestFromFrozenObjectOwner)
    {
        Rig rig;
        ASSERT_NO_FATAL_FAILURE(rig.Initialize());
        const auto key = Key(rig.scene);
        ASSERT_NO_FATAL_FAILURE(rig.Record(101, key, 0));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        const auto changed = Key(rig.scene, 2);
        ASSERT_EQ(&changed.objects->GetObjects(), &key.objects->GetObjects());
        ASSERT_NO_FATAL_FAILURE(rig.Record(102, changed, 0));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        ASSERT_NO_FATAL_FAILURE(rig.Record(103, changed, 102));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());

        // An ordinary scene copy owns an independent table, even if the
        // values, object IDs and the supplied digest happen to match.
        RenderScene copy;
        copy.AddObject(rig.scene.GetObjects().front());
        const auto replaced = Key(copy, 2);
        ASSERT_NE(&replaced.objects->GetObjects(), &changed.objects->GetObjects());
        ASSERT_EQ(replaced.digest, changed.digest);
        ASSERT_NO_FATAL_FAILURE(rig.Record(104, replaced, 0));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        ASSERT_NO_FATAL_FAILURE(rig.Record(105, replaced, 104));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        rig.cache->Discard();
        ASSERT_NO_FATAL_FAILURE(rig.Record(106, replaced, 0));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
    }

    TEST(LocalShadowPassValidation, StaticCacheNeverPromotesAnUnpresentedDrawingOrAbortedGraph)
    {
        Rig rig;
        ASSERT_NO_FATAL_FAILURE(rig.Initialize());
        const auto key = Key(rig.scene);
        ASSERT_NO_FATAL_FAILURE(rig.Record(101, key, 0, Outcome::Rejected));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        ASSERT_NO_FATAL_FAILURE(rig.Record(102, key, 0));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());

        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &rig.device);
        const auto plan = Plan(103);
        const auto changed = Key(rig.scene, 3);
        auto pending = rig.cache->Acquire(graph, *plan, 103, 0, changed);
        ASSERT_TRUE(pending);
        ASSERT_FALSE(pending->reused);
        rig.cache->FinalizeGraph(graph, false);
        rig.cache->Discard();
        RenderGraphValidationAccess::Reset(graph);
        ASSERT_NO_FATAL_FAILURE(rig.Record(104, changed, 0));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
    }

    TEST(LocalShadowPassValidation, StaticCacheRequiresTheOwningGraphSubmissionAndPresentation)
    {
        for (const auto failure : {Outcome::WrongGraph, Outcome::ForeignSubmission, Outcome::WrongFrame})
        {
            SCOPED_TRACE(static_cast<uint32>(failure));
            Rig rig;
            ASSERT_NO_FATAL_FAILURE(rig.Initialize());
            const auto key = Key(rig.scene);
            ASSERT_NO_FATAL_FAILURE(rig.Record(101, key, 0, failure));
            ASSERT_NO_FATAL_FAILURE(rig.Complete());
            EXPECT_EQ(rig.budget->GetSnapshot().activeLeases, 0u);
            ASSERT_NO_FATAL_FAILURE(rig.Record(103, key, 0));
            ASSERT_NO_FATAL_FAILURE(rig.Complete());
        }
    }

    TEST(LocalShadowPassValidation, StaticCacheKeepsDistinctSlotOwnersAndInvalidatesTheWholeCohort)
    {
        Rig rig;
        ASSERT_NO_FATAL_FAILURE(rig.Initialize(2));
        const auto first = Key(rig.scene);
        ASSERT_NO_FATAL_FAILURE(rig.Record(101, first, 0));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        rig.frameSlot = rig.device.frameIndex = 1;
        ASSERT_NO_FATAL_FAILURE(rig.Record(102, first, 0));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        EXPECT_NE(rig.owners[0], rig.owners[1]);
        EXPECT_EQ(rig.budget->GetSnapshot().activeLeases, 2u);
        rig.frameSlot = rig.device.frameIndex = 0;
        ASSERT_NO_FATAL_FAILURE(rig.Record(103, first, 101));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        rig.frameSlot = rig.device.frameIndex = 1;
        ASSERT_NO_FATAL_FAILURE(rig.Record(104, first, 102));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        ASSERT_NO_FATAL_FAILURE(rig.Record(105, Key(rig.scene, 2), 0));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        EXPECT_EQ(rig.budget->GetSnapshot().activeLeases, 1u);
        rig.frameSlot = rig.device.frameIndex = 0;
        ASSERT_NO_FATAL_FAILURE(rig.Record(106, first, 0));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
    }

    TEST(LocalShadowPassValidation, StaticCacheUsesTwoSynchronizedSlotsAcrossThreeRhiFrames)
    {
        Rig rig;
        ASSERT_NO_FATAL_FAILURE(rig.Initialize(2));
        const auto key = Key(rig.scene);
        ASSERT_NO_FATAL_FAILURE(rig.Record(101, key, 0));
        const auto first = rig.instance;
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        rig.frameSlot = 1;
        rig.device.frameIndex = 1;
        ASSERT_NO_FATAL_FAILURE(rig.Record(102, key, 0));
        const auto second = rig.instance;
        ASSERT_NE(first, second);
        ASSERT_NO_FATAL_FAILURE(rig.Complete());

        rig.frameSlot = 0;
        rig.device.frameIndex = 2;
        ASSERT_NO_FATAL_FAILURE(rig.Record(103, key, 101));
        EXPECT_EQ(rig.instance, first);
        const auto third = rig.token;

        // The RHI wraps to zero while the reader of slot zero is still in flight.
        rig.frameSlot = 1;
        rig.device.frameIndex = 0;
        RenderGraph other;
        RenderGraphValidationAccess::SetDevice(other, &rig.device);
        EXPECT_FALSE(rig.cache->Acquire(other, *Plan(104), 104, 0, key));
        ASSERT_NO_FATAL_FAILURE(rig.Record(104, key, 102));
        EXPECT_EQ(rig.instance, second);
        EXPECT_EQ(rig.tracker.Query(third), GPUCompletionStatus::Pending);
        EXPECT_EQ(rig.device.atlasCreations, 2u);
        EXPECT_EQ(rig.device.waits, 0u);
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        EXPECT_EQ(rig.tracker.Query(third), GPUCompletionStatus::Completed);
    }

    TEST(LocalShadowPassValidation, StaticCacheRejectsOutOfRangeSlotsWithoutAliasing)
    {
        Rig rig;
        ASSERT_NO_FATAL_FAILURE(rig.Initialize(2));
        const auto key = Key(rig.scene);
        ASSERT_NO_FATAL_FAILURE(rig.Record(101, key, 0));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &rig.device);
        const auto plan = Plan(102);
        EXPECT_FALSE(rig.cache->Acquire(graph, *plan, 102, 2, key));
        EXPECT_FALSE(rig.cache->Acquire(graph, *plan, 102, RVX_INVALID_INDEX, key));
        EXPECT_EQ(rig.device.atlasCreations, 1u);
        EXPECT_EQ(graph.GetRecordedPassCount(), 0u);
        ASSERT_NO_FATAL_FAILURE(rig.Record(102, key, 101));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
    }

    TEST(LocalShadowPassValidation, StaticCacheShutdownRetiresOnlyAfterLastReaderCompletes)
    {
        Rig rig;
        ASSERT_NO_FATAL_FAILURE(rig.Initialize());
        const auto key = Key(rig.scene);
        ASSERT_NO_FATAL_FAILURE(rig.Record(101, key, 0));
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        ASSERT_NO_FATAL_FAILURE(rig.Record(102, key, 101));
        rig.cache->Shutdown(false);
        rig.cache.reset();
        EXPECT_EQ(rig.device.waits, 0u);
        EXPECT_EQ(rig.retirement.Poll(), GPUCompletionStatus::Pending);
        EXPECT_GT(rig.retirement.GetDiagnostics().entryCount, 0u);
        EXPECT_EQ(rig.budget->GetSnapshot().activeLeases, 1u);
        EXPECT_EQ(rig.budget->GetSnapshot().used.retiring, rig.reserved);
        EXPECT_EQ(rig.budget->GetSnapshot().used.resident, 0u);
        ASSERT_NO_FATAL_FAILURE(rig.Complete());
        EXPECT_EQ(rig.retirement.GetDiagnostics().entryCount, 0u);
        EXPECT_EQ(rig.budget->GetSnapshot().activeLeases, 0u);
        EXPECT_EQ(rig.budget->GetSnapshot().used, RenderWorkBytes{});
    }
}
