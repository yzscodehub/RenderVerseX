#include "Core/Log.h"
#include "GPUScene/GPUSceneUpdate.h"
#include "RHI/RHIDevice.h"
#include "Render/Graph/TransientResourcePool.h"
#include "Render/Lighting/LightManager.h"
#include "Render/Lighting/LightingFramePlan.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Policy/RenderFramePlanCompiler.h"
#include "Render/Renderer/RenderDrawItem.h"
#include "Render/Renderer/RenderDrawPacket.h"
#include "Render/Renderer/RenderSceneDatabase.h"
#include "Renderer/SceneDrawPreparation.h"
#include "Renderer/SceneRendererEvidence.h"
#include "Render/Renderer/SceneRenderer.h"
#include "Render/Renderer/RenderScene.h"
#include "RenderContracts/RenderFramePacketV5.h"
#include "RenderContracts/RenderSceneUpdate.h"
#include "Resources/RenderResourceRegistry.h"
#include "Resources/RenderRetirementQueue.h"
#include "Resources/RenderSubmissionTracker.h"
#include "Runtime/RenderResourceGateway.h"

#include <algorithm>
#include <bit>
#include <gtest/gtest.h>

#include <memory>
#include <random>
#include <utility>
#include <vector>

namespace RVX
{
    class SceneRendererTestAccess final
    {
    public:
        static bool HasFrozenDrawInputs(const SceneRenderer& renderer) noexcept
        {
            return renderer.m_sceneDrawPreparation->m_frozen != nullptr;
        }

        static const PreparedSceneDraws& PreparedDraws(const SceneRenderer& renderer)
        {
            return *renderer.m_preparedSceneDraws;
        }

        static const GPUSceneCommittedMirror& GetCommittedGPUScene(
            const SceneRenderer& renderer)
        {
            return renderer.m_gpuSceneUpdate->GetCommittedMirrorForTesting();
        }

        static void SetGPUScenePublishAllocationFailure(
            SceneRenderer& renderer,
            bool enabled) noexcept
        {
            if (renderer.m_gpuSceneUpdate)
            {
                renderer.m_gpuSceneUpdate->SetThrowOnPublishForTesting(enabled);
            }
        }

        static void SetGPUSceneTier2DiagnosticVersions(
            SceneRenderer& renderer,
            uint64 residentVersion,
            uint64 leaseVersion) noexcept
        {
            renderer.m_renderPolicyDiagnostics.gpuSceneResidentVersion =
                residentVersion;
            renderer.m_renderPolicyDiagnostics.gpuSceneLeaseVersion =
                leaseVersion;
        }

        static void InvalidateRenderFramePlan(SceneRenderer& renderer)
        {
            renderer.InvalidateRenderFramePlan();
        }

        static void SetExecutionReport(
            SceneRenderer& renderer,
            std::vector<RenderPassExecutionReport> passes)
        {
            renderer.m_renderPolicyDiagnostics.planAvailable = true;
            renderer.m_renderPolicyDiagnostics.reportAvailable = false;
            renderer.m_renderPolicyDiagnostics.executionReport = {};
            renderer.m_renderPolicyDiagnostics.executionReport.passes =
                std::move(passes);
        }

        static void FinalizeExecutionReport(
            SceneRenderer& renderer,
            bool graphExecuted) noexcept
        {
            renderer.FinalizeRenderExecutionReportStatus(graphExecuted);
        }

        static void SetSubmissionReadyDiagnostics(
            SceneRenderer& renderer) noexcept
        {
            renderer.m_frameDiagnostics.rendered = true;
            renderer.m_frameDiagnostics.graphCompileValid = true;
        }

        static bool HasSubmissionFailure(const SceneRenderer& renderer) noexcept
        {
            return renderer.HasSubmissionFailure();
        }

        static void SetPersistentAccessSnapshots(
            SceneRenderer& renderer,
            const RHITextureAccessSnapshot& depthAccess,
            std::vector<RHITextureAccessSnapshot> backBufferAccesses,
            uint32 activeBackBufferIndex)
        {
            renderer.m_depthAccessSnapshot = depthAccess;
            renderer.m_backBufferAccessSnapshots = std::move(backBufferAccesses);
            renderer.m_activeBackBufferIndex = activeBackBufferIndex;
        }

        static void PublishProvisionalAccessSnapshots(
            SceneRenderer& renderer,
            const RHITextureAccessSnapshot& depthAccess,
            const RHITextureAccessSnapshot& backBufferAccess) noexcept
        {
            renderer.PublishProvisionalFrameAccessSnapshots(
                &depthAccess, &backBufferAccess);
        }

        static const RHITextureAccessSnapshot& GetDepthAccessSnapshot(
            const SceneRenderer& renderer) noexcept
        {
            return renderer.m_depthAccessSnapshot;
        }

        static const RHITextureAccessSnapshot& GetBackBufferAccessSnapshot(
            const SceneRenderer& renderer,
            uint32 index) noexcept
        {
            return renderer.m_backBufferAccessSnapshots[index];
        }

        static bool HasProvisionalAccessSnapshots(
            const SceneRenderer& renderer) noexcept
        {
            return renderer.m_frameAccessSnapshotRollback.pending;
        }

        static void ConfirmProvisionalAccessSnapshots(
            SceneRenderer& renderer) noexcept
        {
            renderer.ConfirmProvisionalFrameAccessSnapshots();
        }

        static uint64 ObserveMutationEvidenceAfter(
            SceneRenderer& renderer,
            const RenderMutationEvidenceDiagnostics& previous) noexcept
        {
            renderer.m_evidence->m_lastObservedMutationEvidence = previous;
            renderer.UpdateLiveMutationEvidence();
            return renderer.m_evidence->m_mutationEvidenceEpoch;
        }

        static void PublishSubmittedRasterWork(
            SceneRenderer& renderer, RenderGraph& graph, uint64 sequence)
        {
            auto results = std::make_shared<RenderPassRecordResults>();
            results->identity = {&graph, graph.GetGraphIdentity(), graph.GetRecordingGeneration(),
                                 sequence, 0, 9};
            results->opaqueStats.directInstanceUploadBytes = 96;
            results->opaqueStats.directMutationTotals.instanceUploadBytes = 384;
            results->shadowStats.directMutationTotalsSaturated = true;
            renderer.m_activeRenderPassIdentity = results->identity;
            renderer.m_activeRenderPassResults = std::move(results);
            renderer.m_submissionQualifiedFrameDiagnostics = true;
            renderer.RefreshFrameDiagnostics(true, true, true, true, nullptr);
        }
    };

    class RenderSceneTestAccess final
    {
    public:
        // Force the normal resource-rebuild branch without resetting scene,
        // object, palette or presentation history in the reference renderer.
        static void ForceFullRealization(RenderScene& scene, RenderResourceHandle mesh,
                                         const RenderResourceRegistry& registry)
        {
            scene.m_observedResourceContentRevision = registry.GetContentRevision() ^ 1ULL;
            scene.m_watchedResourceRevisions[mesh] = registry.GetContentRevision(mesh) ^ 1ULL;
        }

        static const Mat4* FindObjectMotionHistory(
            const RenderScene& scene,
            uint64 objectId) noexcept
        {
            const auto found = scene.m_lastRenderedObjectTransforms.find(objectId);
            return found != scene.m_lastRenderedObjectTransforms.end()
                ? &found->second.worldMatrix
                : nullptr;
        }

        static const RenderSkinningPaletteMetadata* FindSkinningHistory(
            const RenderScene& scene,
            uint64 objectId) noexcept
        {
            const auto found = scene.m_lastRenderedSkinningPalettes.find(objectId);
            return found != scene.m_lastRenderedSkinningPalettes.end()
                ? &found->second.metadata
                : nullptr;
        }
    };
} // namespace RVX

using namespace RVX;

namespace
{
    class ScopedRenderSceneTestLog final
    {
    public:
        ScopedRenderSceneTestLog()
        {
            if (!Log::GetCoreLogger())
            {
                Log::Initialize();
                m_owned = true;
            }
        }

        ~ScopedRenderSceneTestLog()
        {
            if (m_owned)
            {
                Log::Shutdown();
            }
        }

    private:
        bool m_owned = false;
    };

    class SkinningSemanticTestBuffer final : public RHIBuffer
    {
    public:
        explicit SkinningSemanticTestBuffer(const RHIBufferDesc& desc)
            : m_desc(desc)
            , m_storage(static_cast<size_t>(desc.size))
        {
        }

        uint64 GetSize() const override { return m_desc.size; }
        RHIBufferUsage GetUsage() const override { return m_desc.usage; }
        RHIMemoryType GetMemoryType() const override
        {
            return m_desc.memoryType;
        }
        uint32 GetStride() const override { return m_desc.stride; }
        void* Map() override
        {
            return m_storage.empty() ? nullptr : m_storage.data();
        }
        void Unmap() override {}

    private:
        RHIBufferDesc m_desc;
        std::vector<uint8> m_storage;
    };

    // Only buffer allocation is needed here. The production pool controls
    // aging, lease transitions and the decision to retire a buffer.
    class TransientBufferTestDevice final : public IRHIDevice
    {
    public:
        RHIBufferRef CreateBuffer(const RHIBufferDesc& desc) override
        {
            return MakeRef<SkinningSemanticTestBuffer>(desc);
        }

        RHITextureRef CreateTexture(const RHITextureDesc&) override { return {}; }
        RHITextureViewRef CreateTextureView(RHITexture*, const RHITextureViewDesc&) override { return {}; }
        RHISamplerRef CreateSampler(const RHISamplerDesc&) override { return {}; }
        RHIShaderRef CreateShader(const RHIShaderDesc&) override { return {}; }
        RHIHeapRef CreateHeap(const RHIHeapDesc&) override { return {}; }
        RHITextureRef CreatePlacedTexture(RHIHeap*, uint64, const RHITextureDesc&) override { return {}; }
        RHIBufferRef CreatePlacedBuffer(RHIHeap*, uint64, const RHIBufferDesc&) override { return {}; }
        MemoryRequirements GetTextureMemoryRequirements(const RHITextureDesc&) override { return {}; }
        MemoryRequirements GetBufferMemoryRequirements(const RHIBufferDesc& desc) override { return {desc.size, 1}; }
        RHIDescriptorSetLayoutRef CreateDescriptorSetLayout(const RHIDescriptorSetLayoutDesc&) override { return {}; }
        RHIPipelineLayoutRef CreatePipelineLayout(const RHIPipelineLayoutDesc&) override { return {}; }
        RHIPipelineRef CreateGraphicsPipeline(const RHIGraphicsPipelineDesc&) override { return {}; }
        RHIPipelineRef CreateComputePipeline(const RHIComputePipelineDesc&) override { return {}; }
        RHIDescriptorSetRef CreateDescriptorSet(const RHIDescriptorSetDesc&) override { return {}; }
        RHIQueryPoolRef CreateQueryPool(const RHIQueryPoolDesc&) override { return {}; }
        RHICommandContextRef CreateCommandContext(RHICommandQueueType) override { return {}; }
        uint64 SubmitCommandContext(RHICommandContext*, RHIFence*) override { return 0; }
        uint64 SubmitCommandContexts(std::span<RHICommandContext* const>, RHIFence*) override { return 0; }
        RHISwapChainRef CreateSwapChain(const RHISwapChainDesc&) override { return {}; }
        RHIFenceRef CreateFence(uint64) override { return {}; }
        void WaitForFence(RHIFence*, uint64) override {}
        void WaitIdle() override { ++idleWaits; }
        void BeginFrame() override {}
        void EndFrame() override {}
        uint32 GetCurrentFrameIndex() const override { return 0; }
        RHIStagingBufferRef CreateStagingBuffer(const RHIStagingBufferDesc&) override { return {}; }
        RHIRingBufferRef CreateRingBuffer(const RHIRingBufferDesc&) override { return {}; }
        RHIMemoryStats GetMemoryStats() const override { return {}; }
        void BeginResourceGroup(const char*) override {}
        void EndResourceGroup() override {}
        const RHICapabilities& GetCapabilities() const override { return m_capabilities; }
        RHIBackendType GetBackendType() const override { return RHIBackendType::None; }

        uint32 idleWaits = 0;

    private:
        RHICapabilities m_capabilities{};
    };

    RHIBufferDesc MakeTransientEvictionBufferDesc(uint64 bytes)
    {
        RHIBufferDesc desc;
        desc.size = bytes;
        desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
        desc.stride = sizeof(uint32);
        return desc;
    }

    TEST(RenderSceneValidation,
         AbortedFrameRestoresProvisionalDepthAndActiveBackBufferAccessSnapshots)
    {
        SceneRenderer renderer;
        const RHITextureAccessSnapshot previousDepth =
            MakeRHITextureAccessSnapshot(RHIResourceState::DepthWrite,
                                         RHIShaderStage::None,
                                         GPUQueueDomain::Graphics,
                                         RHIContentValidity::Valid);
        const RHITextureAccessSnapshot previousBackBuffer0 =
            MakeRHITextureAccessSnapshot(RHIResourceState::Present,
                                         RHIShaderStage::None,
                                         GPUQueueDomain::Graphics,
                                         RHIContentValidity::Valid);
        const RHITextureAccessSnapshot previousBackBuffer1 =
            MakeRHITextureAccessSnapshot(RHIResourceState::RenderTarget,
                                         RHIShaderStage::Pixel,
                                         GPUQueueDomain::Graphics,
                                         RHIContentValidity::Valid);
        const RHITextureAccessSnapshot realizedDepth =
            MakeRHITextureAccessSnapshot(RHIResourceState::ShaderResource,
                                         RHIShaderStage::Pixel,
                                         GPUQueueDomain::Graphics,
                                         RHIContentValidity::Valid);
        const RHITextureAccessSnapshot realizedBackBuffer =
            MakeRHITextureAccessSnapshot(RHIResourceState::Present,
                                         RHIShaderStage::None,
                                         GPUQueueDomain::Graphics,
                                         RHIContentValidity::Valid);

        SceneRendererTestAccess::SetPersistentAccessSnapshots(
            renderer,
            previousDepth,
            {previousBackBuffer0, previousBackBuffer1},
            1u);
        SceneRendererTestAccess::PublishProvisionalAccessSnapshots(
            renderer, realizedDepth, realizedBackBuffer);
        EXPECT_TRUE(SceneRendererTestAccess::HasProvisionalAccessSnapshots(renderer));
        EXPECT_EQ(realizedDepth,
                  SceneRendererTestAccess::GetDepthAccessSnapshot(renderer));
        EXPECT_EQ(previousBackBuffer0,
                  SceneRendererTestAccess::GetBackBufferAccessSnapshot(renderer, 0u));
        EXPECT_EQ(realizedBackBuffer,
                  SceneRendererTestAccess::GetBackBufferAccessSnapshot(renderer, 1u));

        // This is the same release path used after RenderAcceptedFrame fails
        // or EndFrame returns a zero submission point.
        renderer.ReleaseUnsubmittedFrame();
        EXPECT_FALSE(SceneRendererTestAccess::HasProvisionalAccessSnapshots(renderer));
        EXPECT_EQ(previousDepth,
                  SceneRendererTestAccess::GetDepthAccessSnapshot(renderer));
        EXPECT_EQ(previousBackBuffer0,
                  SceneRendererTestAccess::GetBackBufferAccessSnapshot(renderer, 0u));
        EXPECT_EQ(previousBackBuffer1,
                  SceneRendererTestAccess::GetBackBufferAccessSnapshot(renderer, 1u));

        SceneRendererTestAccess::PublishProvisionalAccessSnapshots(
            renderer, realizedDepth, realizedBackBuffer);
        GPUCompletionToken completion;
        ASSERT_TRUE(InsertGPUCompletionPoint(
            completion, {GPUQueueDomain::Graphics, 1u}));
        // Completion without a recording boundary cannot own this frame and
        // must not confirm its provisional access snapshots.
        EXPECT_FALSE(renderer.NotifySubmission(completion));
        EXPECT_TRUE(SceneRendererTestAccess::HasProvisionalAccessSnapshots(renderer));
        SceneRendererTestAccess::ConfirmProvisionalAccessSnapshots(renderer);
        EXPECT_FALSE(SceneRendererTestAccess::HasProvisionalAccessSnapshots(renderer));
        EXPECT_EQ(realizedDepth,
                  SceneRendererTestAccess::GetDepthAccessSnapshot(renderer));
        EXPECT_EQ(realizedBackBuffer,
                  SceneRendererTestAccess::GetBackBufferAccessSnapshot(renderer, 1u));
    }

    class IrradianceTestTexture final : public RHITexture
    {
    public:
        explicit IrradianceTestTexture(RHIFormat format) : m_format(format) {}
        uint32 GetWidth() const override { return 16; }
        uint32 GetHeight() const override { return 5; }
        uint32 GetDepth() const override { return 1; }
        uint32 GetMipLevels() const override { return 1; }
        uint32 GetArraySize() const override { return 1; }
        RHIFormat GetFormat() const override { return m_format; }
        RHITextureUsage GetUsage() const override { return RHITextureUsage::ShaderResource; }
        RHITextureDimension GetDimension() const override { return RHITextureDimension::Texture2D; }
        RHISampleCount GetSampleCount() const override { return RHISampleCount::Count1; }

    private:
        RHIFormat m_format;
    };

    class RegistryFixture final
    {
    public:
        explicit RegistryFixture(bool registerAssetIds = false)
            : gateway(MakeConfig()), m_registerAssetIds(registerAssetIds)
        {
            EXPECT_TRUE(registry.Initialize(&gateway.GetStatusTable(),
                                            &retirement));
        }

        ~RegistryFixture()
        {
            registry.Shutdown();
        }

        RenderResourceHandle Add(
            AssetId asset,
            RenderResourceKind kind,
            bool ready,
            std::vector<RenderResourceHandle> dependencies = {},
            const MaterialUploadPayload* materialMetadata = nullptr)
        {
            const RenderResourceReserveResult reserved =
                gateway.ReserveResource(asset, kind);
            EXPECT_EQ(reserved.code, RenderResourceReserveCode::Reserved);
            const RenderResourceHandle handle = reserved.handle;
            PackedRenderResourceStatus status{
                handle.generation,
                RenderResourcePublicState::Reserved,
                RenderResourceFailureCode::None};
            PackedRenderResourceStatus queued = status;
            queued.state = RenderResourcePublicState::UploadQueued;
            EXPECT_TRUE(gateway.GetStatusTable().CompareExchange(
                handle, status, queued, RenderStatusWriter::Update));
            PackedRenderResourceStatus uploading = queued;
            uploading.state = RenderResourcePublicState::Uploading;
            EXPECT_TRUE(gateway.GetStatusTable().CompareExchange(
                handle, queued, uploading, RenderStatusWriter::Render));
            EXPECT_TRUE(registry.BeginPending(handle,
                                              kind,
                                              dependencies,
                                              m_registerAssetIds ? asset : AssetId{}));
            if (materialMetadata)
                EXPECT_TRUE(registry.SetPendingMaterialMetadata(handle, *materialMetadata));
            if (ready)
            {
                EXPECT_TRUE(registry.Commit(handle));
                PackedRenderResourceStatus gpuReady = uploading;
                gpuReady.state = RenderResourcePublicState::GPUReady;
                EXPECT_TRUE(gateway.GetStatusTable().CompareExchange(
                    handle,
                    uploading,
                    gpuReady,
                    RenderStatusWriter::Render));
            }
            return handle;
        }

        RenderResourceHandle AddQueuedWithoutRegistry(
            AssetId asset,
            RenderResourceKind kind)
        {
            const RenderResourceReserveResult reserved =
                gateway.ReserveResource(asset, kind);
            EXPECT_EQ(reserved.code, RenderResourceReserveCode::Reserved);
            const RenderResourceHandle handle = reserved.handle;
            const PackedRenderResourceStatus status{
                handle.generation,
                RenderResourcePublicState::Reserved,
                RenderResourceFailureCode::None};
            PackedRenderResourceStatus queued = status;
            queued.state = RenderResourcePublicState::UploadQueued;
            EXPECT_TRUE(gateway.GetStatusTable().CompareExchange(
                handle, status, queued, RenderStatusWriter::Update));
            return handle;
        }

        RenderResourceHandle AddMeshWithMetadata(
            AssetId asset,
            const MeshUploadCreateInfo& createInfo,
            const std::vector<MeshUploadSubmesh>& submeshes,
            bool includeBoneIndexSemantic = false,
            uint64 cookedRasterOrderKey = 0)
        {
            const RenderResourceReserveResult reserved =
                gateway.ReserveResource(asset, RenderResourceKind::Mesh);
            EXPECT_EQ(reserved.code, RenderResourceReserveCode::Reserved);
            const RenderResourceHandle handle = reserved.handle;
            const PackedRenderResourceStatus status{
                handle.generation,
                RenderResourcePublicState::Reserved,
                RenderResourceFailureCode::None};
            PackedRenderResourceStatus queued = status;
            queued.state = RenderResourcePublicState::UploadQueued;
            EXPECT_TRUE(gateway.GetStatusTable().CompareExchange(
                handle, status, queued, RenderStatusWriter::Update));
            PackedRenderResourceStatus uploading = queued;
            uploading.state = RenderResourcePublicState::Uploading;
            EXPECT_TRUE(gateway.GetStatusTable().CompareExchange(
                handle, queued, uploading, RenderStatusWriter::Render));
            EXPECT_TRUE(registry.BeginPending(handle, RenderResourceKind::Mesh, {},
                                              m_registerAssetIds ? asset : AssetId{}));
            if (cookedRasterOrderKey != 0)
            {
                MeshUploadPayload payload;
                payload.createInfo = createInfo;
                payload.submeshes = submeshes;
                payload.cookedRasterOrderKey = cookedRasterOrderKey;
                EXPECT_TRUE(registry.SetPendingMeshMetadata(handle, payload));
            }
            else
            {
                EXPECT_TRUE(registry.SetPendingMeshMetadata(handle, createInfo, submeshes));
            }
            if (includeBoneIndexSemantic)
            {
                RHIBufferDesc boneIndexDesc;
                boneIndexDesc.size = sizeof(uint32) * 3U;
                boneIndexDesc.usage = RHIBufferUsage::Vertex;
                boneIndexDesc.stride = sizeof(uint32);
                EXPECT_TRUE(registry.AddPendingMeshBuffer(
                    handle,
                    RenderMeshBufferSemantic::BoneIndices,
                    RHIBufferRef(new SkinningSemanticTestBuffer(boneIndexDesc)),
                    boneIndexDesc.size));
            }
            EXPECT_TRUE(registry.Commit(handle));
            PackedRenderResourceStatus gpuReady = uploading;
            gpuReady.state = RenderResourcePublicState::GPUReady;
            EXPECT_TRUE(gateway.GetStatusTable().CompareExchange(
                handle, uploading, gpuReady, RenderStatusWriter::Render));
            return handle;
        }

        void CompletePendingTexture(RenderResourceHandle handle, RHIFormat format)
        {
            ASSERT_TRUE(registry.SetPendingTexture(
                handle, RHITextureRef(new IrradianceTestTexture(format)), 16 * 5 * 8));
            ASSERT_TRUE(registry.Commit(handle));
            const PackedRenderResourceStatus uploading{
                handle.generation, RenderResourcePublicState::Uploading,
                RenderResourceFailureCode::None};
            PackedRenderResourceStatus ready = uploading;
            ready.state = RenderResourcePublicState::GPUReady;
            ASSERT_TRUE(gateway.GetStatusTable().CompareExchange(
                handle, uploading, ready, RenderStatusWriter::Render));
        }

        void CompletePendingMesh(
            RenderResourceHandle handle,
            const MeshUploadCreateInfo& createInfo,
            const std::vector<MeshUploadSubmesh>& submeshes)
        {
            const RenderResourceStatus status =
                gateway.GetStatusTable().Query(handle);
            ASSERT_EQ(status.code, RenderResourceStatusCode::Current);
            ASSERT_EQ(status.state, RenderResourcePublicState::Uploading);
            ASSERT_TRUE(registry.SetPendingMeshMetadata(
                handle, createInfo, submeshes));
            ASSERT_TRUE(registry.Commit(handle));
            const PackedRenderResourceStatus uploading{
                handle.generation,
                RenderResourcePublicState::Uploading,
                RenderResourceFailureCode::None};
            PackedRenderResourceStatus ready = uploading;
            ready.state = RenderResourcePublicState::GPUReady;
            ASSERT_TRUE(gateway.GetStatusTable().CompareExchange(
                handle,
                uploading,
                ready,
                RenderStatusWriter::Render));
        }

        void ReplaceReadyResource(RenderResourceHandle handle,
                                  RenderResourceKind kind,
                                  uint64 sourceRevision,
                                  std::vector<RenderResourceHandle>
                                      dependencies = {})
        {
            const RenderResourceStatus status =
                gateway.GetStatusTable().Query(handle);
            ASSERT_EQ(status.code, RenderResourceStatusCode::Current);
            ASSERT_EQ(status.state, RenderResourcePublicState::GPUReady);
            const PackedRenderResourceStatus ready{
                handle.generation,
                RenderResourcePublicState::GPUReady,
                RenderResourceFailureCode::None};
            PackedRenderResourceStatus queued = ready;
            queued.state = RenderResourcePublicState::ReplacementQueued;
            ASSERT_TRUE(gateway.GetStatusTable().CompareExchange(
                handle, ready, queued, RenderStatusWriter::Update));
            PackedRenderResourceStatus replacing = ready;
            replacing.state = RenderResourcePublicState::Replacing;
            ASSERT_TRUE(gateway.GetStatusTable().CompareExchange(
                handle, queued, replacing, RenderStatusWriter::Render));
            ASSERT_TRUE(registry.BeginPending(
                handle,
                kind,
                dependencies,
                RenderResourceContentOperation::Replace,
                sourceRevision));
            ASSERT_TRUE(registry.Commit(handle));
            ASSERT_TRUE(gateway.GetStatusTable().CompareExchange(
                handle, replacing, ready, RenderStatusWriter::Render));
        }

        static RenderTransportConfig MakeConfig()
        {
            RenderTransportConfig config;
            config.statusSlotCapacity = 1024;
            config.uploadRequestCapacity = 8;
            config.uploadByteCapacity = 1024;
            return config;
        }

        RenderResourceGateway gateway;
        RenderRetirementQueue retirement;
        RenderResourceRegistry registry;

    private:
        bool m_registerAssetIds = false;
    };

    ParticleRenderSnapshotItem MakeParticleFeature()
    {
        ParticleRenderSnapshotItem particle;
        particle.instanceId = 7;
        particle.systemId = 7;
        particle.header.captureSequence = 1;
        particle.header.configurationRevision = 1;
        particle.header.source = {
            .sceneRuntimeId = 1,
            .entitySlot = 7,
            .entityGeneration = 0,
        };
        particle.systemAssetId = {.value = 8};
        particle.systemName = "packet-owned-feature";
        particle.worldBounds = AABB(Vec3{-1.0f}, Vec3{1.0f});
        return particle;
    }

    RenderPrimitiveSnapshot MakePrimitive(
        RenderResourceHandle mesh,
        RenderResourceHandle material = {},
        const Vec3& position = Vec3{0.0f})
    {
        RenderPrimitiveSnapshot primitive;
        primitive.objectId = 42;
        primitive.source = {
            .sceneRuntimeId = 1,
            .entitySlot = 42,
            .entityGeneration = 0,
        };
        primitive.mesh = mesh;
        primitive.material = material;
        primitive.worldTransform = Mat4Identity();
        primitive.worldTransform[3] = Vec4(position, 1.0f);
        primitive.previousWorldTransform = primitive.worldTransform;
        primitive.boundsMin = position - Vec3{1.0f};
        primitive.boundsMax = position + Vec3{1.0f};
        primitive.flags = 0x7U;
        primitive.layerMask = 0x55U;
        primitive.sortKey = 900;
        primitive.skinMatrices.push_back(Mat4Identity());
        return primitive;
    }

    void CompleteFrameIdentity(RenderFrameHeaderV5& header,
                               RenderViewSnapshot& view,
                               uint32 width,
                               uint32 height)
    {
        header.viewFamilyId = 1;
        header.surfaceGeneration = 1;
        header.configurationRevision = 1;
        header.formatRevision = 1;
        header.simulationTick = header.sequence;
        header.deterministicSeed = 1;
        header.outputWidth = width;
        header.outputHeight = height;
        view.identity = {
            .sceneRuntimeId = header.worldRevision,
            .cameraEntityPacked = 1,
        };
        view.cameraCutRevision = 1;
        view.viewportWidth = width;
        view.viewportHeight = height;
        view.deltaTime = 1.0F / 60.0F;
    }

    struct V5FrameInput
    {
        RenderSceneDatabase database;
        std::unique_ptr<const RenderFramePacketV5> frame;
    };

    V5FrameInput MakeFrame(
        uint64 sequence,
        uint64 worldRevision,
        uint64 temporalEpoch,
        bool discontinuity,
        std::vector<RenderPrimitiveSnapshot> primitives)
    {
        V5FrameInput input;
        RenderSceneMutationAccumulator accumulator;
        accumulator.Begin(0, true);
        for (RenderPrimitiveSnapshot& primitive : primitives)
        {
            EXPECT_TRUE(accumulator.UpsertPrimitive(
                std::move(primitive), true));
        }
        EXPECT_TRUE(accumulator.UpsertParticle(MakeParticleFeature(), true));
        accumulator.UpsertSky({});
        accumulator.UpsertEnvironment({});
        EXPECT_TRUE(input.database.Apply(
            accumulator.Build(worldRevision)).IsApplied());

        RenderFrameHeaderV5 header;
        header.sequence = sequence;
        header.requiredSceneRevision = worldRevision;
        header.worldRevision = worldRevision;
        header.temporalEpoch = temporalEpoch;
        header.explicitDiscontinuity = discontinuity;

        RenderViewSnapshot view;
        CompleteFrameIdentity(header, view, 1280, 720);
        view.cameraPosition = {0.0f, 0.0f, 5.0f};
        RenderExtractionDiagnostics diagnostics;
        diagnostics.code = RenderExtractionCode::Complete;
        diagnostics.complete = true;
        input.frame = RenderFramePacketV5::Create(
            header,
            view,
            RenderFrameSettings{},
            RenderFrameCaptureRequest{},
            diagnostics);
        return input;
    }

    std::unique_ptr<const RenderFramePacketV5> MakeFramePacketV5(
        uint64 sequence,
        uint64 requiredSceneRevision,
        uint64 worldRevision = 1,
        uint64 temporalEpoch = 1,
        bool discontinuity = false,
        float32 cameraX = 0.0F)
    {
        RenderFrameHeaderV5 header;
        header.sequence = sequence;
        header.requiredSceneRevision = requiredSceneRevision;
        header.worldRevision = worldRevision;
        header.temporalEpoch = temporalEpoch;
        header.explicitDiscontinuity = discontinuity;
        RenderViewSnapshot view;
        CompleteFrameIdentity(header, view, 1280, 720);
        if (cameraX != 0.0F)
        {
            view.cameraPosition.x = cameraX;
            view.viewMatrix[3].x = -cameraX;
            view.viewProjectionMatrix = view.projectionMatrix * view.viewMatrix;
        }
        RenderExtractionDiagnostics diagnostics;
        diagnostics.code = RenderExtractionCode::Complete;
        diagnostics.complete = true;
        return RenderFramePacketV5::Create(
            header,
            view,
            RenderFrameSettings{},
            RenderFrameCaptureRequest{},
            diagnostics);
    }

    RenderFrameApplyResult Apply(
        RenderScene& scene,
        const RenderResourceRegistry& registry,
        uint64 sequence,
        uint64 worldRevision,
        uint64 temporalEpoch,
        bool discontinuity,
        RenderPrimitiveSnapshot primitive)
    {
        V5FrameInput input = MakeFrame(
            sequence,
            worldRevision,
            temporalEpoch,
            discontinuity,
            {std::move(primitive)});
        EXPECT_NE(input.frame, nullptr);
        return scene.ApplyFrameV5(*input.frame, input.database, registry);
    }

    RenderPrimitiveSnapshot MakeSkinnedPrimitive(
        RenderResourceHandle mesh,
        float32 paletteValue,
        uint64 poseSequence,
        uint64 providerComponentId = 0x0000000A00000001ULL,
        uint64 sourceModelResourceId = 1001,
        uint32 paletteCount = 2)
    {
        RenderPrimitiveSnapshot primitive = MakePrimitive(mesh);
        primitive.skinMatrices.assign(paletteCount, Mat4Identity());
        for (uint32 index = 0; index < paletteCount; ++index)
        {
            primitive.skinMatrices[index][3] = Vec4(
                paletteValue + static_cast<float32>(index), 0.0f, 0.0f, 1.0f);
        }
        primitive.hasSkinningPaletteProvider = true;
        primitive.skinningPalette.providerComponentId = providerComponentId;
        primitive.skinningPalette.sourceModelResourceId = sourceModelResourceId;
        primitive.skinningPalette.poseSequence = poseSequence;
        const SkinningPaletteHash hash = ComputeSkinningPaletteHash(
            primitive.skinMatrices);
        EXPECT_TRUE(hash.IsValid());
        primitive.skinningPalette.paletteHash = hash.value;
        primitive.skinningPalette.paletteCount = hash.matrixCount;
        return primitive;
    }

    template<typename Scene>
    RenderFrameApplyResult ApplyPersistentPrimitive(
        Scene& scene,
        RenderSceneDatabase& database,
        RenderResourceRegistry& registry,
        uint64 sequence,
        RenderPrimitiveSnapshot primitive,
        bool fullReset = false)
    {
        const bool initialPublication = database.GetRevision() == 0;
        const bool useFullReset = fullReset || initialPublication;
        RenderSceneMutationAccumulator accumulator;
        accumulator.Begin(useFullReset ? 0 : database.GetRevision(),
                          useFullReset);
        EXPECT_TRUE(accumulator.UpsertPrimitive(std::move(primitive),
                                                useFullReset));
        const uint64 revision = database.GetRevision() + 1;
        EXPECT_TRUE(database.Apply(accumulator.Build(revision)).IsApplied());
        const std::unique_ptr<const RenderFramePacketV5> frame =
            MakeFramePacketV5(sequence, revision);
        EXPECT_NE(frame, nullptr);
        return frame != nullptr
            ? scene.ApplyFrameV5(*frame, database, registry)
            : RenderFrameApplyResult{};
    }

    template<typename Scene>
    RenderFrameApplyResult ApplyPersistentRemoval(
        Scene& scene,
        RenderSceneDatabase& database,
        RenderResourceRegistry& registry,
        uint64 sequence,
        uint64 objectId)
    {
        RenderSceneMutationAccumulator accumulator;
        accumulator.Begin(database.GetRevision());
        EXPECT_TRUE(accumulator.RemovePrimitive(objectId));
        const uint64 revision = database.GetRevision() + 1;
        EXPECT_TRUE(database.Apply(accumulator.Build(revision)).IsApplied());
        const std::unique_ptr<const RenderFramePacketV5> frame =
            MakeFramePacketV5(sequence, revision);
        EXPECT_NE(frame, nullptr);
        return frame != nullptr
            ? scene.ApplyFrameV5(*frame, database, registry)
            : RenderFrameApplyResult{};
    }

    template<typename Scene>
    RenderFrameApplyResult ApplyPersistentStaticFrame(
        Scene& scene,
        const RenderSceneDatabase& database,
        RenderResourceRegistry& registry,
        uint64 sequence)
    {
        const std::unique_ptr<const RenderFramePacketV5> frame =
            MakeFramePacketV5(sequence, database.GetRevision());
        EXPECT_NE(frame, nullptr);
        return frame != nullptr
            ? scene.ApplyFrameV5(*frame, database, registry)
            : RenderFrameApplyResult{};
    }
} // namespace

TEST(RenderSceneValidation, TransientEvictionUsesPerPoolClock)
{
    ScopedRenderSceneTestLog log;
    TransientBufferTestDevice device;
    TransientResourcePool first;
    TransientResourcePool second;
    first.Initialize(&device);
    second.Initialize(&device);

    const auto idleDesc = MakeTransientEvictionBufferDesc(128);
    const auto inFlightDesc = MakeTransientEvictionBufferDesc(256);
    const auto seedIdleBuffer = [&idleDesc](TransientResourcePool& pool)
    {
        auto idle = pool.AcquireBufferLease(idleDesc);
        return idle && idle.AbortUnsubmitted();
    };
    const auto seedInFlightBuffer = [&inFlightDesc](TransientResourcePool& pool)
    {
        auto pending = pool.AcquireBufferLease(inFlightDesc);
        GPUCompletionToken completion;
        if (!pending || !InsertGPUCompletionPoint(completion, {GPUQueueDomain::Graphics, 7}))
        {
            return RHIBufferRef{};
        }

        RHIBufferRef observed(pending.buffer);
        const auto access = MakeRHIBufferAccessSnapshot(
            RHIResourceState::ShaderResource, RHIShaderStage::Pixel,
            GPUQueueDomain::Graphics, RHIContentValidity::Valid);
        return pending.Commit(completion, access) ? observed : RHIBufferRef{};
    };
    RHIBufferRef firstPending;
    RHIBufferRef secondPending;
    const auto advance = [&](TransientResourcePool& pool, RHIBufferRef& pending, uint32 frame)
    {
        pool.BeginFrame();
        if (frame == 1)
        {
            pending = seedInFlightBuffer(pool);
        }
        if (frame == 1 || frame == 61)
        {
            ASSERT_TRUE(seedIdleBuffer(pool));
        }
        pool.EndFrame();
        ASSERT_TRUE(pending);
        EXPECT_EQ(pool.GetStats().bufferPoolSize, frame % 60 == 0 ? 1u : 2u);
        EXPECT_EQ(pool.GetStats().inFlightBufferLeases, 1u);
        // The test owns one reference. The pool must retain the other until
        // completion is known. A periodic age check cannot wait for GPU idle.
        EXPECT_EQ(pending->GetRefCount(), 2u);
        EXPECT_EQ(device.idleWaits, 0u);
    };

    for (uint32 frame = 1; frame <= 120; ++frame)
    {
        SCOPED_TRACE(frame);
        advance(first, firstPending, frame);
        advance(second, secondPending, frame);
    }

    ASSERT_TRUE(firstPending && secondPending);
    first.Shutdown();
    second.Shutdown();
    EXPECT_EQ(device.idleWaits, 2u);
    EXPECT_EQ(firstPending->GetRefCount(), 1u);
    EXPECT_EQ(secondPending->GetRefCount(), 1u);
}

TEST(RenderSceneValidation, TransientEvictionCadencePausesAndResetsPerPool)
{
    ScopedRenderSceneTestLog log;
    TransientBufferTestDevice device;
    TransientResourcePool running;
    TransientResourcePool paused;
    running.Initialize(&device);
    paused.Initialize(&device);

    const auto desc = MakeTransientEvictionBufferDesc(128);
    const auto start = [&desc](TransientResourcePool& pool)
    {
        pool.BeginFrame();
        auto idle = pool.AcquireBufferLease(desc);
        ASSERT_TRUE(idle);
        ASSERT_TRUE(idle.AbortUnsubmitted());
        pool.EndFrame();
    };
    const auto advance = [](TransientResourcePool& pool, uint32 frames)
    {
        for (uint32 frame = 0; frame < frames; ++frame)
        {
            pool.BeginFrame();
            pool.EndFrame();
        }
    };

    start(running);
    start(paused);
    advance(running, 58);
    running.EndFrame(); // No matching BeginFrame.
    EXPECT_EQ(running.GetStats().bufferPoolSize, 1u);
    advance(running, 1);
    EXPECT_EQ(running.GetStats().bufferPoolSize, 0u);
    EXPECT_EQ(paused.GetStats().bufferPoolSize, 1u);

    advance(paused, 57);
    // An interrupted attempt ages the buffers but does not count as
    // a completed recording. The 59th EndFrame must keep the buffer.
    paused.BeginFrame();
    advance(paused, 1);
    EXPECT_EQ(paused.GetStats().bufferPoolSize, 1u);
    advance(paused, 1);
    EXPECT_EQ(paused.GetStats().bufferPoolSize, 0u);

    advance(paused, 23);
    paused.Shutdown();
    paused.Initialize(&device);
    start(paused);
    advance(paused, 58);
    EXPECT_EQ(paused.GetStats().bufferPoolSize, 1u);
    advance(paused, 1);
    EXPECT_EQ(paused.GetStats().bufferPoolSize, 0u);
    EXPECT_EQ(device.idleWaits, 0u);
}

TEST(RenderSceneValidation, AppliesTransactionallyAndOwnsPacketValues)
{
    RegistryFixture resources;
    const RenderResourceHandle mesh =
        resources.Add({1}, RenderResourceKind::Mesh, true);
    const RenderResourceHandle material =
        resources.Add({2}, RenderResourceKind::Material, true);
    V5FrameInput input =
        MakeFrame(10, 3, 4, false, {MakePrimitive(mesh, material, {2, 0, 0})});
    ASSERT_NE(input.frame, nullptr);

    RenderScene scene;
    RenderFrameApplyResult applied =
        scene.ApplyFrameV5(*input.frame, input.database, resources.registry);
    ASSERT_TRUE(applied.IsApplied());
    input.frame.reset();
    input.database.Clear();

    ASSERT_EQ(scene.GetObjectCount(), 1U);
    const RenderObject& object = scene.GetObject(0);
    EXPECT_EQ(object.mesh, mesh);
    EXPECT_EQ(object.material, material);
    EXPECT_EQ(Vec3(object.worldMatrix[3]), (Vec3{2, 0, 0}));
    EXPECT_EQ(object.skinningMatrices.size(), 1U);
    EXPECT_EQ(scene.GetFeatures().particles.items[0].systemName,
              "packet-owned-feature");
    EXPECT_EQ(scene.GetAcceptedHeader().sequence, 10U);
}

TEST(RenderSceneValidation, VisibleSortMatchesOriginalIndexOrderWithTiesAndDuplicates)
{
    RenderScene scene;
    std::mt19937 random(0x5A17U);
    std::vector<uint32> indices;
    constexpr uint32 objectCount = 4096;
    for (uint32 i = 0; i < objectCount; ++i)
    {
        RenderObject object;
        object.entityId = i + 1;
        // Exercise exact ties, equal distances from opposite positions,
        // high sort-key bits and fractional centers in the same input.
        const auto coordinate = [&]()
        {
            return static_cast<float32>(random() % 65536U) / 123.0f - 256.0f;
        };
        const Vec3 center = i < 512 ? Vec3(i % 2 ? -3.0f : 3.0f, 4.0f, 0.0f)
                                   : Vec3{coordinate(), coordinate(), coordinate()};
        object.bounds = AABB(center - Vec3(0.1f), center + Vec3(0.1f));
        object.sortKey = i < 512 ? 0 : (static_cast<uint64>(random() % 8U) << 40U);
        scene.AddObject(object);
        indices.push_back(i);
        if (i % 11 == 0)
            indices.push_back(i);
    }
    std::shuffle(indices.begin(), indices.end(), random);
    const auto compare = [&](const std::vector<uint32>& input, const Vec3& eye)
    {
        auto expected = input;
        auto actual = input;
        std::sort(expected.begin(), expected.end(), [&](uint32 lhs, uint32 rhs)
        {
            const auto& left = scene.GetObject(lhs);
            const auto& right = scene.GetObject(rhs);
            if (left.sortKey != right.sortKey)
                return left.sortKey < right.sortKey;
            const Vec3 a = left.bounds.GetCenter() - eye;
            const Vec3 b = right.bounds.GetCenter() - eye;
            return dot(a, a) < dot(b, b);
        });
        scene.SortVisibleObjects(actual, eye);
        EXPECT_EQ(actual, expected);
    };
    compare(indices, Vec3(0.0f));
    compare(indices, Vec3(0.125f, -19.37f, 83.25f));
    indices.resize(1024);
    compare(indices, Vec3(1.0f));
    indices.resize(1023);
    compare(indices, Vec3(1.0f));
    indices.resize(17);
    compare(indices, Vec3(-1.0f));
}

TEST(RenderSceneValidation, DrawObjectTableSharesOnlyFrozenDataAndIsolatesEscapedReferences)
{
    RenderScene scene;
    RenderObject first;
    first.entityId = 11;
    first.meshBatches.emplace_back().primitiveData = 77;
    scene.AddObject(first);
    RenderPassRecordContext context;
    context.renderScene = &scene;
    RenderPassRecordResults results;
    const auto graph = MakeRenderPassFrameSnapshot(context, results);
    ASSERT_NE(graph, nullptr);
    ASSERT_EQ(graph->scene.GetObjectCount(), 1u);
    EXPECT_EQ(graph->scene.FindObject(11), scene.FindObject(11));
    EXPECT_EQ(graph->scene.GetObjects().data(), scene.GetObjects().data());
    EXPECT_EQ(graph->scene.GetDrawCount(), 1u);
    EXPECT_FALSE(graph->scene.HasAcceptedFrame());

    // An ordinary scene copy is still an independent editable value.
    RenderScene copied = scene;
    EXPECT_NE(copied.FindObject(11), scene.FindObject(11));
    copied.GetMutableObject(0).meshBatches.clear();
    EXPECT_EQ(graph->scene.GetObject(0).meshBatches.size(), 1u);
    auto other = scene.CaptureDrawObjects();
    auto second = first;
    second.entityId = 12;
    other.AddObject(second);
    EXPECT_NE(other.FindObject(11), scene.FindObject(11));
    EXPECT_EQ(other.GetObjectCount(), 2u);
    EXPECT_EQ(other.GetDrawCount(), 2u);
    EXPECT_EQ(scene.FindObject(12), nullptr);

    auto& escaped = scene.GetMutableObject(0);
    EXPECT_NE(&escaped, graph->scene.FindObject(11));
    escaped.entityId = 22;
    escaped.meshBatches.emplace_back().primitiveData = 99;
    const auto frozen = scene.CaptureDrawObjects();
    escaped.entityId = 33;
    escaped.meshBatches.clear();
    EXPECT_EQ(frozen.FindObject(11), nullptr);
    ASSERT_NE(frozen.FindObject(22), nullptr);
    ASSERT_EQ(frozen.GetDrawCount(), 2u);
    ASSERT_EQ(frozen.GetObject(0).meshBatches.size(), 2u);
    EXPECT_EQ(frozen.GetObject(0).meshBatches[1].primitiveData, 99u);
    const auto afterEdit = scene.CaptureDrawObjects();
    EXPECT_NE(afterEdit.FindObject(33), nullptr);
    EXPECT_EQ(afterEdit.GetDrawCount(), 0u);
    scene.Clear();
    EXPECT_EQ(scene.GetObjectCount(), 0u);
    EXPECT_EQ(graph->scene.GetObject(0).entityId, 11u);
    EXPECT_EQ(graph->scene.GetObject(0).meshBatches[0].primitiveData, 77u);
    RenderScene moved = std::move(other);
    EXPECT_EQ(moved.GetDrawCount(), 2u);
    EXPECT_EQ(other.GetObjectCount(), 0u);
    other.Clear();
    other.AddObject(first);
    EXPECT_EQ(other.GetObjectCount(), 1u);
}

TEST(RenderSceneValidation, RasterProjectionsKeepAssetOrderAcrossReversedMaterialAdmission)
{
    for (const bool reverse : {false, true})
    {
        SCOPED_TRACE(reverse);
        RegistryFixture resources(/*registerAssetIds=*/true);
        // Swap the assets assigned to the first two slots on the second run.
        const auto first = resources.Add({reverse ? 302U : 301U}, RenderResourceKind::Material, true);
        const auto second = resources.Add({reverse ? 301U : 302U}, RenderResourceKind::Material, true);
        const auto low = reverse ? second : first;
        const auto high = reverse ? first : second;
        ASSERT_EQ(resources.registry.GetExactAssetId(low).value, 301U);
        ASSERT_NE(low.slot, high.slot);
        MeshUploadCreateInfo info;
        info.indexCount = 15;
        const auto mesh = resources.AddMeshWithMetadata(
            {305}, info, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles},
                          {3, 3, 0, MeshUploadPrimitiveTopology::Triangles},
                          {6, 3, 0, MeshUploadPrimitiveTopology::Triangles},
                          {9, 3, 0, MeshUploadPrimitiveTopology::Triangles},
                          {12, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
        auto nearObject = MakePrimitive(mesh, high);
        nearObject.submeshes = {
            {0, high, RenderMaterialMode::Opaque},
            {1, low, RenderMaterialMode::Opaque},
            {2, high, RenderMaterialMode::Masked},
            {3, low, RenderMaterialMode::Masked},
            {4, low, RenderMaterialMode::Transparent}};
        auto farObject = nearObject;
        farObject.objectId = 43;
        farObject.source.entitySlot = 43;
        farObject.worldTransform[3].z = -0.25f;
        farObject.previousWorldTransform = farObject.worldTransform;
        auto frame = MakeFrame(1, 1, 1, false, {farObject, nearObject});
        ASSERT_NE(frame.frame, nullptr);
        RenderScene scene;
        ASSERT_TRUE(scene.ApplyFrameV5(*frame.frame, frame.database, resources.registry).IsApplied());
        SceneDrawPreparationInput input{scene};
        input.resources = &resources.registry;
        const auto prepared = SceneDrawPreparation{}.Prepare(input);
        ASSERT_EQ(prepared->drawPlanBuildCode, RenderDrawPlanBuildCode::Built);
        EXPECT_TRUE(prepared->drawPlan.IsValid());
        EXPECT_EQ(prepared->drawPlan.frameSequence, 1U);
        const auto check = [&](const std::vector<RenderDrawItem>& items, uint32 base)
        {
            ASSERT_EQ(items.size(), 4U);
            for (uint32 i = 0; i < 4; ++i)
            {
                const auto& item = items[i];
                EXPECT_EQ(item.material, i < 2 ? low : high);
                EXPECT_EQ(item.submeshIndex, base + (i < 2 ? 1U : 0U));
                EXPECT_EQ(item.packet.objectId, 42U + i % 2U);
                EXPECT_EQ(item.sortKey, BuildOpaqueDrawSortKey(item));
                ASSERT_LT(item.classificationIndex, prepared->classification.entries.size());
                EXPECT_EQ(item.packet,
                          prepared->classification.entries[item.classificationIndex].draw.packet);
            }
        };
        check(prepared->opaqueDrawItems, 0);
        check(prepared->coarseOpaqueDrawItems, 0);
        check(prepared->maskedDrawItems, 2);
        check(prepared->coarseMaskedDrawItems, 2);
        ASSERT_EQ(prepared->transparentDrawItems.size(), 2U);
        EXPECT_EQ(prepared->transparentDrawItems.front().packet.objectId, 43U);
        EXPECT_EQ(prepared->transparentDrawListDiagnostics.orderHash,
                  BuildTransparentDrawOrderHash(prepared->transparentDrawItems));
        for (const auto* stream : {&prepared->GetMeshPassPreparation().depth,
                                   &prepared->GetMeshPassPreparation().opaque})
        {
            ASSERT_EQ(stream->packets.size(), 8U);
            EXPECT_TRUE(stream->stats.HasCompleteRelevantOutcome());
            EXPECT_TRUE(stream->stats.HasExactlyOneReasonPerRejectedPacket());
            for (uint32 i = 0; i < 8; ++i)
            {
                const auto& source = i < 4 ? prepared->coarseOpaqueDrawItems
                                           : prepared->coarseMaskedDrawItems;
                ASSERT_LT(i % 4U, source.size());
                EXPECT_EQ(stream->packets[i].sourceOrdinal, i);
                EXPECT_EQ(stream->packets[i].classificationIndex,
                          source[i % 4U].classificationIndex);
                EXPECT_EQ(stream->packets[i].geometryRasterOrderKey, 0U);
                EXPECT_EQ(stream->packets[i].materialRasterOrderKey, 0U);
            }
        }
    }
}

TEST(RenderSceneValidation, CookedRasterOrderSurvivesRelocatedAssetIdsAndFrozenProjection)
{
    // The first hint deliberately equals the initial physical AssetId.
    // Relocation must not change whether the hint is considered present.
    constexpr std::array<uint64, 2> meshKeys{7964551305995357264ULL, 7964551305995357265ULL};
    constexpr std::array<uint64, 2> materialKeys{17016514002367022575ULL, 17016514002367022576ULL};
    constexpr std::array<uint32, 4> expectedObjects{44, 45, 42, 43};
    MeshUploadCreateInfo info;
    info.indexCount = 6;
    const std::vector<MeshUploadSubmesh> submeshes{
        {0, 3, 0, MeshUploadPrimitiveTopology::Triangles},
        {3, 3, 0, MeshUploadPrimitiveTopology::Triangles}};

    for (const bool relocated : {false, true})
    {
        SCOPED_TRACE(relocated);
        RegistryFixture resources(true);
        // The actual path-derived mesh 239/237 and material 100/96 IDs from
        // the Bistro relocation have opposite order at each root. The test
        // keeps the cooked metadata and scene payload the same at both roots.
        const std::array<AssetId, 2> meshIds{
            AssetId{relocated ? 10728010601496558296ULL : 7964551305995357264ULL},
            AssetId{relocated ? 10728008402473301874ULL : 7964566699158152218ULL}};
        const std::array<AssetId, 2> materialIds{
            AssetId{relocated ? 15998416282755080807ULL : 17016514002367022575ULL},
            AssetId{relocated ? 6595500889586482883ULL : 18020993587779837739ULL}};
        ASSERT_EQ(meshIds[0].value > meshIds[1].value, relocated);
        ASSERT_EQ(materialIds[0].value > materialIds[1].value, relocated);
        std::array<RenderResourceHandle, 2> meshes;
        std::array<RenderResourceHandle, 2> materials;
        for (uint32 i = 0; i < meshes.size(); ++i)
        {
            meshes[i] = resources.AddMeshWithMetadata(meshIds[i], info, submeshes, false, meshKeys[i]);
            MaterialUploadPayload payload;
            payload.cookedRasterOrderKey = materialKeys[i];
            materials[i] = resources.Add(materialIds[i], RenderResourceKind::Material, true, {}, &payload);
            ASSERT_EQ(resources.registry.GetExactAssetId(meshes[i]), meshIds[i]);
            ASSERT_EQ(resources.registry.GetExactAssetId(materials[i]), materialIds[i]);
            ASSERT_EQ(resources.registry.GetRasterOrderKey(meshes[i]), meshKeys[i]);
            ASSERT_EQ(resources.registry.GetRasterOrderKey(materials[i]), materialKeys[i]);
        }

        RenderSceneMutationAccumulator reset;
        reset.Begin(0, true);
        for (uint32 i = 0; i < expectedObjects.size(); ++i)
        {
            const auto material = materials[i / 2];
            auto primitive = MakePrimitive(meshes[i % 2], material, {0, 0, -0.25F});
            primitive.objectId = primitive.source.entitySlot = expectedObjects[i];
            primitive.skinMatrices.clear();
            primitive.submeshes = {{0, material, RenderMaterialMode::Opaque},
                                   {1, material, RenderMaterialMode::Masked}};
            ASSERT_TRUE(reset.UpsertPrimitive(primitive, true));
        }
        RenderSceneDatabase database;
        ASSERT_TRUE(database.Apply(reset.Build(1)).IsApplied());
        SceneDrawPreparation owner;
        RenderScene scene;
        SceneDrawPreparationInput input{scene};
        input.resources = &resources.registry;

        std::shared_ptr<const SceneMeshPassPreparation> immutable;
        for (uint64 sequence = 1; sequence <= 3; ++sequence)
        {
            SCOPED_TRACE(sequence);
            const float32 cameraX = sequence == 3 ? 0.125F : 0.0F;
            const auto frame = MakeFramePacketV5(sequence, database.GetRevision(), 1, 1, false, cameraX);
            ASSERT_NE(frame, nullptr);
            ASSERT_TRUE(scene.ApplyFrameV5(*frame, database, resources.registry).IsApplied());
            input.cameraPosition = {cameraX, 0, 0};
            static_cast<void>(owner.BeginNextFrame());
            const auto prepared = owner.Prepare(input);
            ASSERT_EQ(prepared->drawPlanBuildCode, RenderDrawPlanBuildCode::Built);
            EXPECT_TRUE(prepared->drawPlan.IsValid());
            EXPECT_TRUE(owner.IsClassificationValid(prepared->classification));
            for (const auto* items : {&prepared->opaqueDrawItems, &prepared->maskedDrawItems,
                                      &prepared->coarseOpaqueDrawItems, &prepared->coarseMaskedDrawItems})
            {
                ASSERT_EQ(items->size(), expectedObjects.size());
                for (uint32 i = 0; i < items->size(); ++i)
                {
                    EXPECT_EQ((*items)[i].packet.objectId, expectedObjects[i]);
                    EXPECT_EQ((*items)[i].mesh, meshes[i % 2]);
                    EXPECT_EQ((*items)[i].material, materials[i / 2]);
                }
            }
            const auto& packets = prepared->GetMeshPassPreparation();
            for (const auto* stream : {&packets.depth, &packets.opaque})
            {
                ASSERT_EQ(stream->packets.size(), 2 * expectedObjects.size());
                for (uint32 index = 0; index < stream->packets.size(); ++index)
                {
                    const auto& row = stream->packets[index];
                    const auto i = index % expectedObjects.size();
                    EXPECT_EQ(row.packet.objectId, expectedObjects[i]);
                    EXPECT_EQ(row.packet.submeshIndex, index / expectedObjects.size());
                    EXPECT_EQ(row.geometryAssetId, meshIds[i % 2]);
                    EXPECT_EQ(row.materialAssetId, materialIds[i / 2]);
                    EXPECT_EQ(row.geometryRasterOrderKey, meshKeys[i % 2]);
                    EXPECT_EQ(row.materialRasterOrderKey, materialKeys[i / 2]);
                }
            }
            if (sequence == 2)
            {
                immutable = prepared->GetImmutablePacketSource();
                ASSERT_NE(immutable, nullptr);
            }
            if (sequence == 3)
            {
                EXPECT_TRUE(prepared->reusedCameraIndependentPackets);
                EXPECT_EQ(prepared->GetImmutablePacketSource(), immutable);
            }
            scene.MarkAcceptedFrameRendered();
            ASSERT_TRUE(scene.CommitPendingPresentedSceneReceipt(sequence));
        }
    }
}

TEST(RenderSceneValidation, RasterOrderFallsBackForSyntheticAndStaleCoarseEntries)
{
    for (const bool registerAssetIds : {false, true})
    {
        SCOPED_TRACE(registerAssetIds);
        RegistryFixture resources(registerAssetIds);
        const auto mesh = resources.Add({401}, RenderResourceKind::Mesh, true);
        const auto material = resources.Add({402}, RenderResourceKind::Material, true);
        PreparedSceneDraws state;
        state.classification.entries.resize(3);
        for (uint32 i = 0; i < 3; ++i)
        {
            RenderDrawItem item;
            item.classificationIndex = i;
            item.mesh = mesh;
            item.material = material;
            item.packet.objectId = 3U - i;
            state.coarseOpaqueDrawItems.push_back(item);
        }
        // A culled row with a stale generation must keep both lists in their
        // original order, even when the two visible entries are fully resolved.
        state.opaqueDrawItems = {state.coarseOpaqueDrawItems[0], state.coarseOpaqueDrawItems[1]};
        if (registerAssetIds)
        {
            ++state.coarseOpaqueDrawItems.back().material.generation;
        }
        Detail::OrderAssetBackedRasterDraws(state, &resources.registry);
        EXPECT_EQ(state.opaqueDrawItems.front().packet.objectId, 3U);
        EXPECT_EQ(state.coarseOpaqueDrawItems.front().packet.objectId, 3U);
        EXPECT_EQ(state.coarseOpaqueDrawItems.back().packet.objectId, 1U);
        if (registerAssetIds)
        {
            EXPECT_EQ(state.coarseOpaqueDrawItems.back().material.generation, material.generation + 1U);
            state.coarseOpaqueDrawItems.back().material = material;
            Detail::OrderAssetBackedRasterDraws(state, nullptr);
            EXPECT_EQ(state.opaqueDrawItems.front().packet.objectId, 3U);
            Detail::OrderAssetBackedRasterDraws(state, &resources.registry);
            EXPECT_EQ(state.opaqueDrawItems.front().packet.objectId, 2U);
            EXPECT_EQ(state.coarseOpaqueDrawItems.front().packet.objectId, 1U);
        }
    }
}

TEST(RenderSceneValidation, MaterialReceiptValidatesDuplicatesAndOwnsOnlyTheWinningTextures)
{
    RenderPassRecordResults results;
    MaterialParameterTableBindingEvidence row;
    row.material = {11, 1};
    row.contentRevision = 3;
    row.descriptorContentKey = 12;
    row.descriptorRevision = 7;
    row.textureEntries.push_back({MaterialUploadTextureSlot::BaseColor, {52, 2}, 4});
    ASSERT_TRUE(results.RecordSuccessfulMaterialBinding(row));
    const auto& stored = results.successfulMaterialBindings;
    ASSERT_EQ(1u, stored.size());
    ASSERT_EQ(1u, stored[0].textureEntries.size());
    row.textureEntries[0].contentRevision = 0;
    EXPECT_FALSE(results.RecordSuccessfulMaterialBinding(row));
    EXPECT_EQ(4u, stored[0].textureEntries[0].contentRevision);
    row.textureEntries[0].contentRevision = 5;
    ASSERT_TRUE(results.RecordSuccessfulMaterialBinding(row));
    EXPECT_EQ(4u, stored[0].textureEntries[0].contentRevision);
    ++row.descriptorContentKey;
    ASSERT_TRUE(results.RecordSuccessfulMaterialBinding(row));
    EXPECT_EQ(5u, stored[0].textureEntries[0].contentRevision);

    auto earlier = stored.front();
    --earlier.descriptorRevision;
    earlier.textureEntries[0].contentRevision = 6;
    ASSERT_TRUE(results.RecordSuccessfulMaterialBindingReceipt(earlier));
    EXPECT_EQ(5u, stored[0].textureEntries[0].contentRevision);
    ++row.material.generation;
    row.textureEntries.clear();
    ASSERT_TRUE(results.RecordSuccessfulMaterialBinding(row));
    ASSERT_EQ(2u, stored.size());
    EXPECT_EQ(5u, stored[0].textureEntries[0].contentRevision);
    EXPECT_TRUE(stored[1].textureEntries.empty());
}

TEST(RenderSceneValidation, StaticPreparationRequiresTheSameViewAndReissuesTheExactFrame)
{
    RegistryFixture resources;
    MeshUploadCreateInfo info;
    info.indexCount = 3;
    const auto mesh = resources.AddMeshWithMetadata(
        {8117}, info, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    RenderSceneMutationAccumulator reset;
    reset.Begin(0, true);
    ASSERT_TRUE(reset.UpsertPrimitive(MakePrimitive(mesh, {}, {0, 0, -3}), true));
    RenderSceneDatabase database;
    ASSERT_TRUE(database.Apply(reset.Build(1)).IsApplied());
    RenderScene scene;
    SceneDrawPreparation owner;
    SceneDrawPreparationInput input{scene};
    input.resources = &resources.registry;
    const auto tick = [&](uint64 sequence, bool present = true)
    {
        static_cast<void>(owner.BeginNextFrame());
        EXPECT_TRUE(ApplyPersistentStaticFrame(scene, database, resources.registry, sequence).IsApplied());
        auto prepared = owner.Prepare(input);
        if (present)
        {
            scene.MarkAcceptedFrameRendered();
            EXPECT_TRUE(scene.CommitPendingPresentedSceneReceipt(sequence));
        }
        return prepared;
    };

    EXPECT_FALSE(tick(1)->reusedStaticPreparation);
    const auto original = tick(2);
    ASSERT_EQ(original->drawPlanBuildCode, RenderDrawPlanBuildCode::Built);
    const auto reused = tick(3);
    ASSERT_TRUE(reused->reusedStaticPreparation);
    EXPECT_NE(original.get(), reused.get());
    EXPECT_EQ(&original->GetMeshPassPreparation(), &reused->GetMeshPassPreparation());
    EXPECT_EQ(original->drawPlan.frameSequence, 2u);
    EXPECT_EQ(reused->drawPlan.frameSequence, 3u);
    EXPECT_NE(original->drawPlan.semanticHash, reused->drawPlan.semanticHash);
    EXPECT_TRUE(original->drawPlan.IsValid());
    EXPECT_TRUE(reused->drawPlan.IsValid());
    const auto reference = SceneDrawPreparation{}.Prepare(input);
    EXPECT_FALSE(reference->drawPlan.passWitness.Matches(reference->drawPlan.passes));
    ASSERT_TRUE(reused->drawPlan.passWitness.Matches(reused->drawPlan.passes));
    EXPECT_TRUE(reused->drawPlan.passWitness.Matches(reference->drawPlan.passes));
    EXPECT_EQ(reused->drawPlan.semanticHash, reference->drawPlan.semanticHash);
    EXPECT_EQ(reused->visibleObjectIndices, reference->visibleObjectIndices);
    // A retained graph must outlive future camera changes and owner resets.
    RenderPassRecordContext context;
    context.identity.frameSequence = 3;
    context.preparedDraws = reused;
    context.drawPlan = &reused->drawPlan;
    context.meshPassPreparation = &reused->GetMeshPassPreparation();
    context.view.meshPassPreparation = context.meshPassPreparation;
    RenderPassRecordResults results;
    const auto frozen = MakeRenderPassFrameSnapshot(context, results);
    ASSERT_TRUE(frozen->drawPlan.passWitness.Matches(frozen->drawPlan.passes));
    ASSERT_FALSE(frozen->drawPlan.passes[2].entries.empty());
    EXPECT_NE(frozen->drawPlan.passes[2].entries.data(), reused->drawPlan.passes[2].entries.data());
    auto edited = frozen->drawPlan;
    auto& shadow = edited.passes[2];
    ASSERT_EQ(shadow.pass, RenderPassKind::Shadow);
    ASSERT_EQ(std::bit_cast<uint32>(shadow.entries.front().viewDepth), 0u);
    shadow.entries.front().viewDepth = std::bit_cast<float32>(0x80000000u);
    EXPECT_FALSE(edited.passWitness.Matches(edited.passes));
    EXPECT_FALSE(edited.IsValid());
    shadow.entries.front().viewDepth = 0.0f;
    ASSERT_TRUE(edited.IsValid());
    ++shadow.entries.front().packet.arguments.instanceCount;
    EXPECT_FALSE(edited.IsValid());
    --shadow.entries.front().packet.arguments.instanceCount;
    shadow.stats.materialIdentityHash ^= 1;
    EXPECT_FALSE(edited.IsValid());
    shadow.stats.materialIdentityHash ^= 1;
    shadow.structurallyValid = false;
    EXPECT_FALSE(edited.IsValid());
    shadow.structurallyValid = true;
    ++edited.frameSequence;
    EXPECT_TRUE(edited.passWitness.Matches(edited.passes));
    EXPECT_FALSE(edited.IsValid());
    EXPECT_TRUE(frozen->drawPlan.IsValid());
    EXPECT_EQ(&frozen->GetMeshPassPreparation(), &reused->GetMeshPassPreparation());
    EXPECT_EQ(frozen->view.meshPassPreparation, &frozen->GetMeshPassPreparation());
    ASSERT_FALSE(frozen->GetMeshPassPreparation().opaque.packets.empty());
    const auto* packets = frozen->GetMeshPassPreparation().opaque.packets.data();

    // A borrowed stream cannot acquire the renderer's lifetime merely by
    // attaching an unrelated owner, even when packet values are identical.
    auto borrowed = reused->GetMeshPassPreparation();
    context.view.meshPassPreparation = &borrowed;
    const auto mismatched = MakeRenderPassFrameSnapshot(context, results);
    EXPECT_NE(&mismatched->GetMeshPassPreparation(), &reused->GetMeshPassPreparation());
    context.meshPassPreparation = &borrowed;
    const auto copied = MakeRenderPassFrameSnapshot(context, results);
    EXPECT_NE(&copied->GetMeshPassPreparation(), &borrowed);
    EXPECT_NE(copied->GetMeshPassPreparation().opaque.packets.data(), packets);
    borrowed.Clear();
    EXPECT_EQ(copied->GetMeshPassPreparation().opaque.packets.size(),
              reused->GetMeshPassPreparation().opaque.packets.size());

    input.cameraForward.x = .1f;
    input.cameraPosition.z = 1.0f;
    const auto moved = tick(4);
    EXPECT_FALSE(moved->reusedStaticPreparation);
    auto different = moved->drawPlan;
    different.passWitness = reused->drawPlan.passWitness;
    EXPECT_FALSE(different.passWitness.Matches(different.passes));
    EXPECT_TRUE(different.IsValid());
    EXPECT_NE(&moved->GetMeshPassPreparation(), &frozen->GetMeshPassPreparation());
    input.natureAttributeFlags = ViewData::RVX_LANDSCAPE_ATTRIBUTES;
    EXPECT_FALSE(tick(5, false)->reusedStaticPreparation);
    EXPECT_FALSE(tick(6)->reusedStaticPreparation);
    EXPECT_TRUE(tick(7)->reusedStaticPreparation);
    static_cast<void>(owner.Clear());
    EXPECT_FALSE(tick(8)->reusedStaticPreparation);
    EXPECT_FALSE(tick(10)->reusedStaticPreparation);
    EXPECT_EQ(frozen->GetMeshPassPreparation().opaque.packets.data(), packets);
    EXPECT_EQ(frozen->view.meshPassPreparation, &frozen->GetMeshPassPreparation());
    EXPECT_EQ(frozen->drawPlan.frameSequence, 3u);

    // The graph can release its original recording while compatibility
    // consumers still hold copies. Only the packet block stays shared.
    RenderPassFrameSnapshot assigned;
    {
        const auto source = MakeRenderPassFrameSnapshot(context, results);
        assigned = *source;
        EXPECT_FALSE(assigned.drawPlanValidation.IsFrozen(assigned.drawPlan));
    }
    RenderPassFrameSnapshot movedCopy(std::move(assigned));
    RenderPassFrameSnapshot finalCopy;
    finalCopy = std::move(movedCopy);
    RenderPassFrameSnapshot constructed(finalCopy);
    for (const auto* copy : {&constructed, &finalCopy})
    {
        EXPECT_EQ(copy->view.renderFrameExecutionPlan, &copy->executionPlan);
        EXPECT_EQ(copy->view.renderDrawPlan, &copy->drawPlan);
        EXPECT_EQ(copy->view.renderVisibility, &copy->visibility);
        EXPECT_EQ(copy->view.meshPassPreparation, &copy->GetMeshPassPreparation());
        EXPECT_EQ(copy->view.instanceBatchPlans, &copy->instanceBatchPlans);
        EXPECT_EQ(copy->view.renderFrameExecutionReport, &results.executionReport);
        EXPECT_FALSE(copy->drawPlanValidation.IsFrozen(copy->drawPlan));
    }
    constructed.view.renderDrawPlan = &original->drawPlan;
    constructed.view.meshPassPreparation = &borrowed;
    finalCopy = constructed;
    EXPECT_EQ(finalCopy.view.renderDrawPlan, nullptr);
    EXPECT_EQ(finalCopy.view.meshPassPreparation, nullptr);
}

TEST(RenderSceneValidation, RendererReleasesOnlyItsOwnFrozenObjectTableBeforeMotion)
{
    for (const bool keepExternalReader : {false, true})
    {
        SCOPED_TRACE(keepExternalReader);
        RegistryFixture resources(true);
        MeshUploadCreateInfo info;
        info.indexCount = 3;
        const auto mesh = resources.AddMeshWithMetadata(
            {8118}, info, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
        const auto material = resources.Add({8119}, RenderResourceKind::Material, true);
        auto moving = MakePrimitive(mesh, material, {0, 0, -0.25F});
        moving.skinMatrices.clear();
        auto fixed = moving;
        fixed.objectId = fixed.source.entitySlot = 43;
        RenderSceneMutationAccumulator reset;
        reset.Begin(0, true);
        ASSERT_TRUE(reset.UpsertPrimitive(moving, true));
        ASSERT_TRUE(reset.UpsertPrimitive(fixed, true));
        RenderSceneDatabase database;
        ASSERT_TRUE(database.Apply(reset.Build(1)).IsApplied());
        SceneRenderer renderer;
        const auto& scene = renderer.GetRenderScene();
        // ApplyFrameV5 calls BuildMaterialDrawLists, which drives the renderer's
        // own SceneDrawPreparation::Prepare. Do not create a second owner here.
        const auto apply = [&](uint64 sequence, float32 cameraX)
        {
            const auto frame = MakeFramePacketV5(sequence, database.GetRevision(),
                                                 1, 1, false, cameraX);
            ASSERT_NE(frame, nullptr);
            ASSERT_TRUE(renderer.ApplyFrameV5(*frame, database, resources.registry).IsApplied());
            const auto& prepared = SceneRendererTestAccess::PreparedDraws(renderer);
            ASSERT_EQ(prepared.drawPlanBuildCode, RenderDrawPlanBuildCode::Built);
            ASSERT_EQ(prepared.drawPlan.frameSequence, sequence);
            ASSERT_TRUE(prepared.hasPreparedVisibility);
            ASSERT_FALSE(prepared.GetMeshPassPreparation().opaque.packets.empty());
            ASSERT_NE(prepared.GetImmutablePacketSource(), nullptr);
            ASSERT_TRUE(SceneRendererTestAccess::HasFrozenDrawInputs(renderer));
        };
        ASSERT_NO_FATAL_FAILURE(apply(1, 0));
        renderer.MarkAcceptedFramePresented();
        ASSERT_NO_FATAL_FAILURE(apply(2, 0));
        renderer.MarkAcceptedFramePresented();
        ASSERT_EQ(scene.GetObjectCount(), 2U);
        ASSERT_FALSE(scene.GetObject(0).HasSkinningData());
        const auto* table = &scene.GetObjects();
        const auto* storage = scene.GetObjects().data();
        const auto packets = SceneRendererTestAccess::PreparedDraws(renderer).GetImmutablePacketSource();
        ASSERT_NO_FATAL_FAILURE(apply(3, 0));
        ASSERT_TRUE(SceneRendererTestAccess::PreparedDraws(renderer).reusedStaticPreparation);
        renderer.MarkAcceptedFramePresented();
        ASSERT_NO_FATAL_FAILURE(apply(4, 0.125F));
        ASSERT_TRUE(SceneRendererTestAccess::PreparedDraws(renderer).reusedCameraIndependentPackets);
        ASSERT_EQ(SceneRendererTestAccess::PreparedDraws(renderer).GetImmutablePacketSource(), packets);
        renderer.MarkAcceptedFramePresented();
        ASSERT_TRUE(SceneRendererTestAccess::HasFrozenDrawInputs(renderer));
        ASSERT_EQ(&scene.GetObjects(), table);
        ASSERT_EQ(scene.GetObjects().data(), storage);
        const auto reader = keepExternalReader ? scene.CaptureDrawObjects() : RenderScene{};
        if (keepExternalReader)
            ASSERT_EQ(reader.GetObjects().data(), storage);

        moving.worldTransform[3].x = 0.0625F;
        moving.boundsMin.x += 0.0625F;
        moving.boundsMax.x += 0.0625F;
        RenderSceneMutationAccumulator update;
        update.Begin(1);
        ASSERT_TRUE(update.UpsertPrimitive(moving));
        ASSERT_TRUE(database.Apply(update.Build(2)).IsApplied());
        ASSERT_NO_FATAL_FAILURE(apply(5, 0.125F));
        ASSERT_EQ(scene.GetPendingPresentedSceneReceipt().realizationMode,
                  RenderSceneRealizationMode::Incremental);
        EXPECT_EQ(scene.GetRetainedStats().lastRebuiltObjectCount, 1U);
        EXPECT_EQ(scene.GetGPUSceneChangedObjectIds(), (std::vector<uint64>{42}));
        EXPECT_FALSE(SceneRendererTestAccess::PreparedDraws(renderer).reusedStaticPreparation);
        ASSERT_NE(scene.FindObject(42), nullptr);
        EXPECT_EQ(scene.FindObject(42)->worldMatrix[3].x, 0.0625F);
        EXPECT_EQ(scene.FindObject(42)->previousWorldMatrix[3].x, 0.0F);
        if (keepExternalReader)
        {
            EXPECT_NE(&scene.GetObjects(), table);
            EXPECT_NE(scene.GetObjects().data(), storage);
            ASSERT_NE(reader.FindObject(42), nullptr);
            EXPECT_EQ(reader.FindObject(42)->worldMatrix[3].x, 0.0F);
            EXPECT_EQ(reader.FindObject(42)->bounds.GetMin().x, -1.0F);
            EXPECT_EQ(reader.FindObject(42)->objectRevision, 1U);
        }
        else
        {
            EXPECT_EQ(&scene.GetObjects(), table);
            EXPECT_EQ(scene.GetObjects().data(), storage);
        }
    }
}

TEST(RenderSceneValidation, MovingCameraMatchesColdVisibilityDepthOrderAndDrawIdentity)
{
    RegistryFixture resources(true);
    const auto material = resources.Add({8811}, RenderResourceKind::Material, true);
    MeshUploadCreateInfo info;
    info.indexCount = 9;
    const auto mesh = resources.AddMeshWithMetadata(
        {8812}, info, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles},
                       {3, 3, 0, MeshUploadPrimitiveTopology::Triangles},
                       {6, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    auto a = MakePrimitive(mesh, material);
    a.submeshes = {{0, material, RenderMaterialMode::Opaque},
                   {1, material, RenderMaterialMode::Masked},
                   {2, material, RenderMaterialMode::Transparent}};
    auto b = a;
    b.objectId = b.source.entitySlot = 43;
    b.material = resources.Add({8813}, RenderResourceKind::Material, true);
    for (auto& submesh : b.submeshes)
        submesh.material = b.material;
    b.worldTransform[3].x = 0.5f;
    b.boundsMin.x += 0.5f;
    b.boundsMax.x += 0.5f;
    b.worldTransform[3].z = -0.25f;
    b.previousWorldTransform = b.worldTransform;
    RenderSceneMutationAccumulator reset;
    reset.Begin(0, true);
    ASSERT_TRUE(reset.UpsertPrimitive(a, true));
    ASSERT_TRUE(reset.UpsertPrimitive(b, true));
    RenderSceneDatabase database;
    ASSERT_TRUE(database.Apply(reset.Build(1)).IsApplied());
    RenderScene scene;
    SceneDrawPreparation owner;
    SceneDrawPreparationInput input{scene};
    input.resources = &resources.registry;
    const auto step = [&](uint64 sequence, float32 x, float32 forward)
    {
        static_cast<void>(owner.BeginNextFrame());
        RenderFrameHeaderV5 header;
        header.sequence = sequence;
        header.worldRevision = header.temporalEpoch = header.requiredSceneRevision = 1;
        RenderViewSnapshot view;
        CompleteFrameIdentity(header, view, 1280, 720);
        view.cameraPosition = {x, 0, 0};
        view.cameraDirection = {0, 0, forward};
        view.viewMatrix[3].x = -x;
        view.viewProjectionMatrix = view.viewMatrix;
        view.inverseViewProjectionMatrix[3].x = x;
        RenderExtractionDiagnostics diagnostics;
        diagnostics.complete = true;
        diagnostics.code = RenderExtractionCode::Complete;
        const auto frame = RenderFramePacketV5::Create(
            header, view, RenderFrameSettings{}, RenderFrameCaptureRequest{}, diagnostics);
        EXPECT_NE(frame, nullptr);
        if (frame)
            EXPECT_TRUE(scene.ApplyFrameV5(*frame, database, resources.registry).IsApplied());
        input.cameraPosition = view.cameraPosition;
        input.cameraForward = view.cameraDirection;
        const auto prepared = owner.Prepare(input);
        scene.MarkAcceptedFrameRendered();
        EXPECT_TRUE(scene.CommitPendingPresentedSceneReceipt(sequence));
        return prepared;
    };
    const auto compareCold = [&](const PreparedSceneDraws& actual)
    {
        const auto cold = SceneDrawPreparation{}.Prepare(input);
        ASSERT_TRUE(cold->drawPlan.IsValid());
        ASSERT_TRUE(actual.drawPlan.IsValid());
        if (actual.reusedCameraIndependentPackets)
            EXPECT_TRUE(actual.drawPlan.passWitness.Matches(cold->drawPlan.passes));
        EXPECT_EQ(actual.drawPlan.semanticHash, cold->drawPlan.semanticHash);
        for (size_t pass = 0; pass < actual.drawPlan.passes.size(); ++pass)
        {
            const auto& current = actual.drawPlan.passes[pass];
            // Force the independent integrity check even if this view has a witness.
            EXPECT_TRUE(current.IsValid());
            EXPECT_EQ(current.entries, cold->drawPlan.passes[pass].entries);
            EXPECT_EQ(current.stats, cold->drawPlan.passes[pass].stats);
        }
        EXPECT_EQ(actual.drawPlan.frameSequence, cold->drawPlan.frameSequence);
        EXPECT_EQ(actual.classification.stats, cold->classification.stats);
        EXPECT_EQ(actual.visibleObjectIndices, cold->visibleObjectIndices);
        EXPECT_EQ(actual.visibility.cpuVisibleObjectMask, cold->visibility.cpuVisibleObjectMask);
        EXPECT_EQ(actual.coarseCandidateObjectIndices, cold->coarseCandidateObjectIndices);
        const auto& projected = actual.candidates.GetCandidates();
        const auto& reference = cold->candidates.GetCandidates();
        ASSERT_EQ(projected.size(), reference.size());
        for (size_t i = 0; i < projected.size(); ++i)
        {
            const auto& x = projected[i];
            const auto& y = reference[i];
            EXPECT_EQ(x.candidateIndex, y.candidateIndex);
            EXPECT_EQ(x.sourcePacketIndex, y.sourcePacketIndex);
            EXPECT_EQ(x.sourceOrdinal, y.sourceOrdinal);
            EXPECT_EQ(x.objectIndex, y.objectIndex);
            EXPECT_EQ(x.pass, y.pass);
            EXPECT_EQ(x.objectVisible, y.objectVisible);
            EXPECT_EQ(x.drawable, y.drawable);
            EXPECT_EQ(x.layerMask, y.layerMask);
            EXPECT_EQ(x.worldBounds.GetMin(), y.worldBounds.GetMin());
            EXPECT_EQ(x.worldBounds.GetMax(), y.worldBounds.GetMax());
        }
        EXPECT_EQ(actual.transparentDrawListDiagnostics.orderHash,
                  cold->transparentDrawListDiagnostics.orderHash);
        const auto compareStream = [](const MeshPassPacketStream& live, const MeshPassPacketStream& fresh)
        {
            ASSERT_EQ(live.packets.size(), fresh.packets.size());
            for (size_t i = 0; i < live.packets.size(); ++i)
            {
                EXPECT_EQ(live.packets[i].packet, fresh.packets[i].packet);
                EXPECT_EQ(live.packets[i].classificationIndex, fresh.packets[i].classificationIndex);
                EXPECT_EQ(live.packets[i].viewDepth, fresh.packets[i].viewDepth);
            }
            EXPECT_EQ(live.sortedGPUCandidatePacketIndices, fresh.sortedGPUCandidatePacketIndices);
            ASSERT_EQ(live.sortedGPUCandidates.size(), fresh.sortedGPUCandidates.size());
            for (size_t i = 0; i < live.sortedGPUCandidates.size(); ++i)
                EXPECT_EQ(live.sortedGPUCandidates[i].viewDepth, fresh.sortedGPUCandidates[i].viewDepth);
            ASSERT_EQ(live.groups.size(), fresh.groups.size());
            for (size_t i = 0; i < live.groups.size(); ++i)
            {
                EXPECT_EQ(live.groups[i].key, fresh.groups[i].key);
                EXPECT_EQ(live.groups[i].first, fresh.groups[i].first);
                EXPECT_EQ(live.groups[i].count, fresh.groups[i].count);
            }
        };
        const auto& live = actual.GetMeshPassPreparation();
        const auto& fresh = cold->GetMeshPassPreparation();
        compareStream(live.depth, fresh.depth);
        compareStream(live.opaque, fresh.opaque);
        compareStream(live.transparent, fresh.transparent);
        compareStream(live.shadow, fresh.shadow);
    };
    static_cast<void>(step(1, 0, -1));
    const auto original = step(2, 0, -1);
    ASSERT_EQ(original->transparentDrawItems.size(), 2U);
    EXPECT_EQ(original->transparentDrawItems.front().packet.objectId, 43U);
    const auto originalHash = original->drawPlan.semanticHash;
    const auto reversed = step(3, 0, 1);
    ASSERT_TRUE(reversed->reusedCameraIndependentPackets);
    EXPECT_FALSE(reversed->reusedStaticPreparation);
    EXPECT_TRUE(reversed->drawPlan.passWitness.Matches(reversed->drawPlan.passes));
    EXPECT_TRUE(owner.IsClassificationValid(reversed->classification));
    auto altered = reversed->classification;
    ASSERT_FALSE(altered.entries.empty());
    ++altered.entries.front().draw.packet.arguments.indexCount;
    EXPECT_FALSE(owner.IsClassificationValid(altered));
    altered = reversed->classification;
    ++altered.stats.materialBindingCount;
    EXPECT_FALSE(owner.IsClassificationValid(altered));
    altered = reversed->classification;
    altered.structurallyValid = false;
    EXPECT_FALSE(owner.IsClassificationValid(altered));
    EXPECT_FALSE(reversed->drawPlan.passWitness.Matches(original->drawPlan.passes));
    auto changedDepth = reversed->drawPlan;
    ASSERT_FALSE(changedDepth.passes[0].entries.empty());
    changedDepth.passes[0].entries.front().viewDepth += 1.0f;
    EXPECT_FALSE(changedDepth.passWitness.Matches(changedDepth.passes));
    EXPECT_FALSE(changedDepth.IsValid());
    ASSERT_EQ(reversed->transparentDrawItems.size(), 2U);
    EXPECT_EQ(reversed->transparentDrawItems.front().packet.objectId, 42U);
    compareCold(*reversed);
    const auto outside = step(4, 20, 1);
    ASSERT_TRUE(outside->reusedCameraIndependentPackets);
    EXPECT_TRUE(outside->visibleObjectIndices.empty());
    EXPECT_TRUE(outside->transparentDrawItems.empty());
    compareCold(*outside);
    const auto returned = step(5, 0, -1);
    EXPECT_TRUE(returned->reusedCameraIndependentPackets);
    compareCold(*returned);
    EXPECT_EQ(original->drawPlan.semanticHash, originalHash);
    EXPECT_TRUE(original->drawPlan.IsValid());
    EXPECT_EQ(original->transparentDrawItems.front().packet.objectId, 43U);

    // Keep membership fixed through multiple depth/order changes before
    // crossing the frustum again. Retained old snapshots must not change.
    const auto moving = step(6, 0.05f, 1);
    ASSERT_TRUE(moving->reusedCameraIndependentPackets);
    compareCold(*moving);
    const auto movingAgain = step(7, 0.10f, -1);
    ASSERT_TRUE(movingAgain->reusedCameraIndependentPackets);
    compareCold(*movingAgain);
    EXPECT_TRUE(moving->drawPlan.IsValid());
    EXPECT_TRUE(returned->drawPlan.IsValid());
    EXPECT_TRUE(original->drawPlan.IsValid());

    // The cached view must be independent even when the edited copy has
    // the same membership, allocation sizes and source packet ordering.
    for (const auto lane : {0U, 1U, 2U})
    {
        SCOPED_TRACE(lane);
        auto edited = movingAgain->drawPlan;
        auto& pass = edited.passes[lane];
        ASSERT_FALSE(pass.entries.empty());
        auto& entry = pass.entries.front();
        const auto& source = movingAgain->drawPlan.passes[lane].entries.front();
        entry.cpuVisible = !source.cpuVisible;
        EXPECT_FALSE(edited.passWitness.Matches(edited.passes));
        EXPECT_FALSE(edited.IsValid());
        entry = source;
        entry.classificationIndex ^= 1U;
        EXPECT_FALSE(edited.passWitness.Matches(edited.passes));
        EXPECT_FALSE(edited.IsValid());
        entry = source;
        entry.viewDepth = std::bit_cast<float32>(
            std::bit_cast<uint32>(source.viewDepth) ^ 0x80000000U);
        EXPECT_FALSE(edited.passWitness.Matches(edited.passes));
        EXPECT_FALSE(edited.IsValid());
        entry = source;
        ++pass.stats.uniqueMaterialCount;
        EXPECT_FALSE(edited.passWitness.Matches(edited.passes));
        EXPECT_FALSE(edited.IsValid());
        EXPECT_TRUE(movingAgain->drawPlan.passWitness.Matches(movingAgain->drawPlan.passes));
    }

    const auto partial = step(8, 2.25f, -1);
    ASSERT_TRUE(partial->reusedCameraIndependentPackets);
    ASSERT_EQ(partial->visibleObjectIndices.size(), 1U);
    compareCold(*partial);
    const auto replaced = step(9, -1.75f, -1);
    ASSERT_TRUE(replaced->reusedCameraIndependentPackets);
    ASSERT_EQ(replaced->visibleObjectIndices.size(), 1U);
    EXPECT_NE(partial->visibleObjectIndices, replaced->visibleObjectIndices);
    const auto* before = partial->drawPlan.FindPass(RenderPassKind::Opaque);
    const auto* after = replaced->drawPlan.FindPass(RenderPassKind::Opaque);
    ASSERT_NE(before, nullptr);
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(before->stats.visiblePacketCount, after->stats.visiblePacketCount);
    EXPECT_NE(before->stats.visibleIdentityHash, after->stats.visibleIdentityHash);
    EXPECT_NE(before->stats.materialIdentityHash, after->stats.materialIdentityHash);
    EXPECT_NE(before->stats.semanticGroupHash, after->stats.semanticGroupHash);
    compareCold(*replaced);
    EXPECT_TRUE(partial->drawPlan.passWitness.Matches(partial->drawPlan.passes));
    EXPECT_FALSE(partial->drawPlan.passWitness.Matches(replaced->drawPlan.passes));
    const auto both = step(10, 0, -1);
    compareCold(*both);

    input.occlusionRequested = true;
    const auto settingsChanged = step(11, 0, 1);
    EXPECT_FALSE(settingsChanged->reusedCameraIndependentPackets);
    compareCold(*settingsChanged);
    auto& exposed = scene.GetMutableObject(0);
    exposed.visible = false;
    const auto edited = step(12, 0, -1);
    EXPECT_FALSE(edited->reusedCameraIndependentPackets);
    compareCold(*edited);
    exposed.visible = true;
    const auto restored = step(13, 0, 1);
    EXPECT_FALSE(restored->reusedCameraIndependentPackets);
    compareCold(*restored);
}

TEST(RenderSceneValidation, ParallelCameraPlansMatchSerialRebuildAcrossDisocclusion)
{
    const auto compareStream = [](const MeshPassPacketStream& actual, const MeshPassPacketStream& cold)
    {
        const auto compareRows = [](const auto& a, const auto& b)
        {
            ASSERT_EQ(a.size(), b.size());
            for (size_t i = 0; i < a.size(); ++i)
            {
                EXPECT_EQ(BuildRenderPreparedDrawPacketSignature(a[i]),
                          BuildRenderPreparedDrawPacketSignature(b[i]));
                EXPECT_EQ(std::bit_cast<uint32>(a[i].viewDepth), std::bit_cast<uint32>(b[i].viewDepth));
                EXPECT_EQ(a[i].geometryAssetId, b[i].geometryAssetId);
                EXPECT_EQ(a[i].materialAssetId, b[i].materialAssetId);
            }
        };
        compareRows(actual.packets, cold.packets);
        EXPECT_EQ(actual.sortedGPUCandidatePacketIndices, cold.sortedGPUCandidatePacketIndices);
        compareRows(actual.sortedGPUCandidates, cold.sortedGPUCandidates);
    };
    RegistryFixture resources(true);
    const auto firstMaterial = resources.Add({8911}, RenderResourceKind::Material, true);
    const auto secondMaterial = resources.Add({8912}, RenderResourceKind::Material, true);
    MeshUploadCreateInfo info;
    info.indexCount = 3;
    const auto mesh = resources.AddMeshWithMetadata(
        {8913}, info, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    RenderSceneMutationAccumulator reset;
    reset.Begin(0, true);
    constexpr uint32 count = 1152;
    for (uint32 i = 0; i < count; ++i)
    {
        const auto material = i % 2 == 0 ? firstMaterial : secondMaterial;
        auto primitive = MakePrimitive(mesh, material,
            {i % 2 == 0 ? -0.5f : 0.5f, 0.0f, float32(i % 17) / 32.0f});
        primitive.objectId = primitive.source.entitySlot = i + 1;
        primitive.submeshes = {{0, material, RenderMaterialMode::Opaque}};
        ASSERT_TRUE(reset.UpsertPrimitive(primitive, true));
    }
    RenderSceneDatabase database;
    ASSERT_TRUE(database.Apply(reset.Build(1)).IsApplied());
    RenderScene scene;
    SceneDrawPreparation owner;
    SceneDrawPreparationInput input{scene};
    input.resources = &resources.registry;
    std::shared_ptr<const PreparedSceneDraws> retained;
    uint64 retainedHash = 0;
    uint64 sequence = 0;
    for (float32 x : {0.0f, 0.1f, 0.2f, -1.75f, 1.75f, 0.0f})
    {
        static_cast<void>(owner.BeginNextFrame());
        RenderFrameHeaderV5 header;
        header.sequence = ++sequence;
        header.worldRevision = header.temporalEpoch = header.requiredSceneRevision = 1;
        RenderViewSnapshot view;
        CompleteFrameIdentity(header, view, 2560, 1440);
        view.cameraPosition = {x, 0.0f, 0.0f};
        // Make consecutive frames differ in depth even before membership changes.
        view.cameraDirection = {0.0f, 0.0f, sequence % 2 ? 1.0f : -1.0f};
        view.viewMatrix[3].x = -x;
        view.viewProjectionMatrix = view.viewMatrix;
        view.inverseViewProjectionMatrix[3].x = x;
        RenderExtractionDiagnostics diagnostics;
        diagnostics.complete = true;
        diagnostics.code = RenderExtractionCode::Complete;
        const auto frame = RenderFramePacketV5::Create(
            header, view, RenderFrameSettings{}, RenderFrameCaptureRequest{}, diagnostics);
        ASSERT_NE(frame, nullptr);
        ASSERT_TRUE(scene.ApplyFrameV5(*frame, database, resources.registry).IsApplied());
        input.cameraPosition = view.cameraPosition;
        input.cameraForward = view.cameraDirection;
        const auto live = owner.Prepare(input);
        ASSERT_TRUE(live->drawPlan.IsValid());
        scene.MarkAcceptedFrameRendered();
        ASSERT_TRUE(scene.CommitPendingPresentedSceneReceipt(sequence));
        if (sequence < 3)
            continue;

        ASSERT_TRUE(live->reusedCameraIndependentPackets);
        const auto& streams = live->GetMeshPassPreparation();
        ASSERT_EQ(count, streams.opaque.packets.size());
        ASSERT_EQ(count, streams.depth.packets.size());
        ASSERT_EQ(count, streams.shadow.packets.size());
        ASSERT_EQ(live->visibleObjectIndices.size(), std::abs(x) > 1.5f ? count / 2 : count);
        const auto cold = SceneDrawPreparation{}.Prepare(input);
        const auto& reference = cold->GetMeshPassPreparation();
        compareStream(streams.depth, reference.depth);
        compareStream(streams.opaque, reference.opaque);
        compareStream(streams.shadow, reference.shadow);
        const auto serial = BuildRenderViewDrawPlan(sequence, 0, cold->classification,
                                                    cold->GetMeshPassPreparation(), cold->visibility);
        ASSERT_TRUE(serial.IsSuccess());
        EXPECT_EQ(live->drawPlan.semanticHash, serial.plan.semanticHash);
        EXPECT_TRUE(live->drawPlan.passWitness.Matches(serial.plan.passes));
        EXPECT_EQ(live->visibleObjectIndices, cold->visibleObjectIndices);
        EXPECT_EQ(live->coarseCandidateObjectIndices, cold->coarseCandidateObjectIndices);
        if (sequence == 4)
        {
            retained = live;
            retainedHash = live->drawPlan.semanticHash;
        }
    }
    ASSERT_NE(retained, nullptr);
    EXPECT_TRUE(retained->drawPlan.IsValid());
    EXPECT_EQ(retained->drawPlan.semanticHash, retainedHash);
    EXPECT_EQ(retained->visibleObjectIndices.size(), count / 2);
}

TEST(RenderSceneValidation, FrozenPlanProofNeverTransfersToAnEditableCopy)
{
    RegistryFixture resources;
    MeshUploadCreateInfo info;
    info.indexCount = 3;
    const auto mesh = resources.AddMeshWithMetadata(
        {8117}, info, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    RenderSceneMutationAccumulator reset;
    reset.Begin(0, true);
    ASSERT_TRUE(reset.UpsertPrimitive(MakePrimitive(mesh, {}, {0, 0, -3}), true));
    RenderSceneDatabase database;
    ASSERT_TRUE(database.Apply(reset.Build(1)).IsApplied());
    RenderScene scene;
    ASSERT_TRUE(ApplyPersistentStaticFrame(scene, database, resources.registry, 1).IsApplied());
    SceneDrawPreparationInput input{scene};
    input.resources = &resources.registry;
    auto prepared = SceneDrawPreparation{}.Prepare(input);
    ASSERT_TRUE(prepared->drawPlan.IsValid());
    RenderPassRecordContext context;
    context.identity.frameSequence = 1;
    context.drawPlan = &prepared->drawPlan;
    RenderPassRecordResults results;
    const auto original = MakeRenderPassFrameSnapshot(context, results);
    RenderPassExecutionData execution;
    execution.frameSnapshot = original;
    EXPECT_TRUE(original->drawPlanValidation.IsFrozen(original->drawPlan));
    EXPECT_EQ(execution.GetDrawPlan(), &original->drawPlan);

    auto copy = std::make_shared<RenderPassFrameSnapshot>(*original);
    execution.frameSnapshot = copy;
    EXPECT_FALSE(copy->drawPlanValidation.IsFrozen(copy->drawPlan));
    EXPECT_EQ(execution.GetDrawPlan(), &copy->drawPlan);
    auto& pass = copy->drawPlan.passes.front();
    ASSERT_FALSE(pass.entries.empty());
    ++pass.entries.front().sourcePacketIndex;
    copy->view.renderDrawPlan = &copy->drawPlan;
    copy->drawPlanValidation = original->drawPlanValidation;
    EXPECT_FALSE(copy->drawPlanValidation.IsFrozen(copy->drawPlan));
    EXPECT_EQ(execution.GetDrawPlan(), nullptr);
    context.drawPlan = &copy->drawPlan;
    execution.frameSnapshot = MakeRenderPassFrameSnapshot(context, results);
    EXPECT_EQ(execution.GetDrawPlan(), nullptr);
    execution.frameSnapshot = original;
    EXPECT_EQ(execution.GetDrawPlan(), &original->drawPlan);
}

TEST(RenderSceneValidation, StaticFramesKeepNaturePublicationAndAdvanceOnlyFrameIdentity)
{
    RegistryFixture resources;
    RenderSceneMutationAccumulator reset;
    reset.Begin(0, true);
    VegetationRenderSnapshotItem vegetation;
    vegetation.componentId = 53;
    vegetation.header.source = {.sceneRuntimeId = 1, .entitySlot = 2, .entityGeneration = 1};
    vegetation.header.captureSequence = 1;
    vegetation.header.configurationRevision = 1;
    ASSERT_TRUE(reset.UpsertVegetation(vegetation, true));
    RenderSceneDatabase database;
    ASSERT_TRUE(database.Apply(reset.Build(1)).IsApplied());

    RenderScene scene;
    ASSERT_TRUE(ApplyPersistentStaticFrame(scene, database, resources.registry, 1).IsApplied());
    scene.MarkAcceptedFrameRendered();
    ASSERT_TRUE(ApplyPersistentStaticFrame(scene, database, resources.registry, 2).IsApplied());
    ASSERT_EQ(scene.GetFeatures().vegetation.size(), 1U);
    EXPECT_EQ(scene.GetFeatures().metadata.natureFrameSequence, 2U);
    EXPECT_EQ(scene.GetFeatures().vegetation.front().header, vegetation.header);
    EXPECT_EQ(scene.GetFeatures().metadata.sequence, 1U);
}

TEST(RenderSceneValidation,
     ViewLayerFilteringDoesNotMutateRetainedObjectsOrLights)
{
    RenderScene scene;

    RenderLight unitless;
    unitless.lightId = 99;
    EXPECT_FALSE(scene.AddLight(unitless));
    EXPECT_EQ(scene.GetLightCount(), 0U);

    RenderObject includedObject;
    includedObject.entityId = 1;
    includedObject.drawable = true;
    includedObject.visible = true;
    includedObject.layerMask = 0x00000001U;
    includedObject.bounds = AABB(Vec3(-0.1F, -0.1F, 0.2F),
                                 Vec3(0.1F, 0.1F, 0.3F));
    scene.AddObject(includedObject);

    RenderObject excludedObject = includedObject;
    excludedObject.entityId = 2;
    excludedObject.layerMask = 0x00000002U;
    scene.AddObject(excludedObject);

    RenderLight excludedDirectional;
    excludedDirectional.lightId = 3;
    excludedDirectional.type = RenderLight::Type::Directional;
    excludedDirectional.intensity = 8.0F;
    excludedDirectional.intensityUnit = RenderLightIntensityUnit::Lux;
    excludedDirectional.canonicalIntensityUnit = RenderLightIntensityUnit::Lux;
    excludedDirectional.layerMask = 0x00000002U;
    excludedDirectional.castsShadow = true;
    EXPECT_TRUE(scene.AddLight(excludedDirectional));

    RenderLight includedDirectional = excludedDirectional;
    includedDirectional.lightId = 4;
    includedDirectional.intensity = 2.0F;
    includedDirectional.layerMask = 0x00000001U;
    EXPECT_TRUE(scene.AddLight(includedDirectional));

    RenderLight excludedPoint;
    excludedPoint.lightId = 5;
    excludedPoint.type = RenderLight::Type::Point;
    excludedPoint.intensityUnit = RenderLightIntensityUnit::Candela;
    excludedPoint.canonicalIntensityUnit = RenderLightIntensityUnit::Candela;
    excludedPoint.layerMask = 0x00000002U;
    EXPECT_TRUE(scene.AddLight(excludedPoint));

    RenderLight includedPoint = excludedPoint;
    includedPoint.lightId = 6;
    includedPoint.layerMask = 0x00000001U;
    EXPECT_TRUE(scene.AddLight(includedPoint));

    RenderViewSnapshot view;
    view.cullingMask = 0x00000001U;
    view.viewProjectionMatrix = Mat4Identity();
    std::vector<uint32> visibleObjects;
    scene.CullAgainstView(view, visibleObjects);

    ASSERT_EQ(1U, visibleObjects.size());
    EXPECT_EQ(0U, visibleObjects.front());
    // The view cannot alter the retained scene: a second view can select the
    // other object and all lights remain available to future cameras.
    EXPECT_EQ(2U, scene.GetObjectCount());
    EXPECT_EQ(4U, scene.GetLightCount());
    EXPECT_EQ(0x00000002U, scene.GetLight(0).layerMask);

    const PrimaryDirectionalLightRecordInput primary =
        SelectPrimaryDirectionalLightRecordInput(scene, view.cullingMask);
    ASSERT_TRUE(primary.selected);
    EXPECT_FLOAT_EQ(2.0F, primary.intensity);
    EXPECT_TRUE(primary.castsShadow);

    LightManager lights;
    lights.CollectLights(scene, view.cullingMask);
    EXPECT_FLOAT_EQ(2.0F, lights.GetMainLight().intensity);
    EXPECT_EQ(1U, lights.GetPointLightCount());
    EXPECT_EQ(0U, lights.GetPointShadowRequestCount());
}

TEST(RenderSceneValidation,
     NormalizesRetainedLightIntensityAndPreservesAuthoringMetadata)
{
    RegistryFixture resources;
    RenderLightSnapshot snapshot;
    snapshot.lightId = 88;
    snapshot.source = {
        .sceneRuntimeId = 1,
        .entitySlot = 88,
        .entityGeneration = 0,
    };
    snapshot.type = RenderLightType::Point;
    snapshot.intensityUnit = RenderLightIntensityUnit::Lumen;
    snapshot.intensity = 12.5663706144F;
    snapshot.colorTemperatureKelvin = 5000.0F;

    RenderSceneMutationAccumulator accumulator;
    accumulator.Begin(0, true);
    ASSERT_TRUE(accumulator.UpsertLight(snapshot, true));
    accumulator.UpsertSky({});
    accumulator.UpsertEnvironment({});
    RenderSceneDatabase database;
    ASSERT_TRUE(database.Apply(accumulator.Build(1)).IsApplied());

    const std::unique_ptr<const RenderFramePacketV5> frame =
        MakeFramePacketV5(1, 1);
    ASSERT_NE(frame, nullptr);
    RenderScene scene;
    ASSERT_TRUE(scene.ApplyFrameV5(*frame, database, resources.registry).IsApplied());

    ASSERT_EQ(scene.GetLightCount(), 1U);
    const RenderLight& light = scene.GetLight(0);
    EXPECT_NEAR(light.intensity, 1.0F, 1.0e-5F);
    EXPECT_EQ(light.intensityUnit, RenderLightIntensityUnit::Lumen);
    EXPECT_EQ(light.canonicalIntensityUnit,
              RenderLightIntensityUnit::Candela);
    ASSERT_TRUE(light.colorTemperatureKelvin.has_value());
    EXPECT_FLOAT_EQ(*light.colorTemperatureKelvin, 5000.0F);
}

TEST(RenderSceneValidation,
     RejectsInvalidPhotometricLightAtMutationBoundary)
{
    RenderLightSnapshot snapshot;
    snapshot.lightId = 89;
    snapshot.source = {
        .sceneRuntimeId = 1,
        .entitySlot = 89,
        .entityGeneration = 0,
    };
    snapshot.type = RenderLightType::Directional;
    snapshot.intensityUnit = RenderLightIntensityUnit::Lumen;

    RenderSceneMutationAccumulator accumulator;
    accumulator.Begin(0, true);
    EXPECT_FALSE(accumulator.UpsertLight(snapshot, true));
    EXPECT_TRUE(accumulator.Build(1).lights.empty());
}

TEST(RenderSceneValidation,
     LightManagerCollectsExactlyTheImmutableLightingPlanSelection)
{
    LightingFramePlanRequest request;
    request.frameIdentity = {
        .frameSequence = 1,
        .sceneRevision = 2,
        .surfaceGeneration = 3,
        .configurationRevision = 4,
    };
    request.viewIdentity = {
        .sceneRuntimeId = 5,
        .cameraEntityPacked = 6,
    };
    request.sceneLightStateHash = 7;
    request.lightingConfigurationRevision = 8;
    request.qualityRevision = 9;
    request.pointLightCapacity = 3;
    request.spotLightCapacity = 3;
    request.lightCandidates = {
        {.lightId = 40,
         .type = RenderLightType::Directional,
         .priority = 20,
         .direction = {0.0F, -1.0F, 0.0F},
         .color = {1.0F, 0.9F, 0.8F},
         .normalizedIntensity = 120000.0F,
         .castsShadows = true},
        {.lightId = 41,
         .type = RenderLightType::Directional,
         .priority = 10,
         .normalizedIntensity = 30000.0F},
        {.lightId = 1,
         .type = RenderLightType::Point,
         .priority = 5,
         .position = {1.0F, 0.0F, 0.0F},
         .normalizedIntensity = 4.0F,
         .range = 2.0F,
         .castsShadows = true},
        {.lightId = 2,
         .type = RenderLightType::Spot,
         .priority = 9,
         .position = {2.0F, 0.0F, 0.0F},
         .normalizedIntensity = 3.0F,
         .range = 3.0F,
         .innerConeRadians = 0.25F,
         .outerConeRadians = 0.50F,
         .castsShadows = true},
        {.lightId = 3,
         .type = RenderLightType::Point,
         .priority = 6,
         .position = {3.0F, 0.0F, 0.0F},
         .normalizedIntensity = 2.0F,
         .range = 4.0F},
    };

    const LightingFramePlanBuildResult built =
        LightingFramePlanBuilder{}.Build(request);
    ASSERT_TRUE(built.Succeeded()) << built.diagnostic;
    ASSERT_TRUE(built.plan.IsValid());

    LightManager lights;
    ASSERT_TRUE(lights.CollectLights(built.plan));
    // CPU collection only stages immutable data.  A plan becomes bindable
    // after LightManager maps and fully replaces all GPU upload buffers.
    EXPECT_FALSE(lights.IsLightingPlanBound());
    EXPECT_EQ(lights.GetLightingPlanCollectionCode(),
              LightingPlanCollectionCode::Staged);
    EXPECT_EQ(lights.GetLightingPlanIdentity(), 0U);
    EXPECT_EQ(lights.GetPrimaryDirectionalLightId(), 40U);
    EXPECT_TRUE(lights.HasPrimaryDirectionalShadowRequest());
    EXPECT_FLOAT_EQ(lights.GetMainLight().intensity, 120000.0F);
    ASSERT_EQ(lights.GetPointLights().size(), 2U);
    EXPECT_FLOAT_EQ(lights.GetPointLights()[0].position.x, 3.0F);
    EXPECT_FLOAT_EQ(lights.GetPointLights()[1].position.x, 1.0F);
    EXPECT_EQ(lights.GetSpotLightCount(), 1U);
    EXPECT_EQ(lights.GetPointShadowRequestCount(), 1U);
    EXPECT_EQ(lights.GetSpotShadowRequestCount(), 1U);
    EXPECT_EQ(lights.GetPlanLocalLightRequestedCount(), 3U);
    EXPECT_EQ(lights.GetPlanLocalLightAdmittedCount(), 3U);
    EXPECT_EQ(lights.GetPlanLocalLightOverflowCount(), 0U);
}

TEST(RenderSceneValidation,
     LightManagerUsesPlanAggregateAndPerTypeOverflowEvidence)
{
    LightingFramePlanRequest request;
    request.frameIdentity = {
        .frameSequence = 1,
        .sceneRevision = 2,
        .surfaceGeneration = 3,
        .configurationRevision = 4,
    };
    request.viewIdentity = {
        .sceneRuntimeId = 5,
        .cameraEntityPacked = 6,
    };
    request.sceneLightStateHash = 7;
    request.lightingConfigurationRevision = 8;
    request.qualityRevision = 9;
    request.pointLightCapacity = 1;
    request.spotLightCapacity = 1;
    request.allowLocalLightTruncation = true;
    request.lightCandidates = {
        {.lightId = 1,
         .type = RenderLightType::Point,
         .priority = 1,
         .normalizedIntensity = 1.0F,
         .range = 1.0F},
        {.lightId = 2,
         .type = RenderLightType::Spot,
         .priority = 2,
         .normalizedIntensity = 1.0F,
         .range = 1.0F,
         .innerConeRadians = 0.25F,
         .outerConeRadians = 0.50F},
        {.lightId = 3,
         .type = RenderLightType::Point,
         .priority = 0,
         .normalizedIntensity = 1.0F,
         .range = 1.0F},
    };

    const LightingFramePlanBuildResult built =
        LightingFramePlanBuilder{}.Build(request);
    ASSERT_TRUE(built.Succeeded()) << built.diagnostic;
    ASSERT_TRUE(built.plan.GetCapacityEvidence().overflowed);

    LightManager lights;
    ASSERT_TRUE(lights.CollectLights(built.plan));
    EXPECT_EQ(lights.GetPlanLocalLightRequestedCount(), 3U);
    EXPECT_EQ(lights.GetPlanLocalLightAdmittedCount(), 2U);
    EXPECT_EQ(lights.GetPlanLocalLightOverflowCount(), 1U);
    EXPECT_EQ(lights.GetPointLightCount(), 1U);
    EXPECT_EQ(lights.GetSpotLightCount(), 1U);
    EXPECT_EQ(lights.GetPointLightRequestedCount(), 2U);
    EXPECT_EQ(lights.GetSpotLightRequestedCount(), 1U);
    EXPECT_EQ(lights.GetPointLightOverflowCount(), 1U);
    EXPECT_EQ(lights.GetSpotLightOverflowCount(), 0U);
}

TEST(RenderSceneValidation,
     LightManagerFailsClosedWhenLightingPlanCannotFitPerTypeBuffers)
{
    LightingFramePlanRequest request;
    request.frameIdentity = {
        .frameSequence = 1,
        .sceneRevision = 2,
        .surfaceGeneration = 3,
        .configurationRevision = 4,
    };
    request.viewIdentity = {
        .sceneRuntimeId = 5,
        .cameraEntityPacked = 6,
    };
    request.sceneLightStateHash = 7;
    request.lightingConfigurationRevision = 8;
    request.qualityRevision = 9;
    request.pointLightCapacity = LightManager::MaxPointLights + 1U;
    request.spotLightCapacity = 1;
    request.lightCandidates.reserve(request.pointLightCapacity);
    for (uint32 index = 0; index < request.pointLightCapacity; ++index)
    {
        request.lightCandidates.push_back(
            {.lightId = static_cast<uint64>(index) + 1U,
             .type = RenderLightType::Point,
             .position = {static_cast<float32>(index), 0.0F, 0.0F},
             .normalizedIntensity = 1.0F,
             .range = 1.0F});
    }

    const LightingFramePlanBuildResult built =
        LightingFramePlanBuilder{}.Build(request);
    ASSERT_TRUE(built.Succeeded()) << built.diagnostic;

    LightManager lights;
    EXPECT_FALSE(lights.CollectLights(built.plan));
    EXPECT_EQ(lights.GetLightingPlanCollectionCode(),
              LightingPlanCollectionCode::PerTypeCapacityExceeded);
    EXPECT_FALSE(lights.IsLightingPlanBound());
    EXPECT_EQ(lights.GetPointLightCount(), 0U);
    EXPECT_EQ(lights.GetPlanLocalLightAdmittedCount(), 0U);
}

TEST(RenderSceneValidation,
     AppliesV5DirectlyFromPersistentDatabaseWithoutCompatibilityPacket)
{
    RegistryFixture resources;
    const RenderResourceHandle mesh =
        resources.Add({31}, RenderResourceKind::Mesh, true);
    const RenderResourceHandle material =
        resources.Add({32}, RenderResourceKind::Material, true);

    RenderSceneMutationAccumulator reset;
    reset.Begin(0, true);
    ASSERT_TRUE(reset.UpsertPrimitive(
        MakePrimitive(mesh, material, {4.0F, 0.0F, 0.0F}), true));
    reset.UpsertSky(RenderSkySnapshot{});
    reset.UpsertEnvironment(RenderEnvironmentSnapshot{});
    RenderSceneDatabase database;
    ASSERT_TRUE(database.Apply(reset.Build(3)).IsApplied());

    RenderFrameHeaderV5 header;
    header.sequence = 77;
    header.requiredSceneRevision = 3;
    header.worldRevision = 9;
    header.temporalEpoch = 2;
    RenderViewSnapshot view;
    CompleteFrameIdentity(header, view, 1280, 720);
    RenderExtractionDiagnostics diagnostics;
    diagnostics.complete = true;
    const auto frame = RenderFramePacketV5::Create(
        header,
        view,
        RenderFrameSettings{},
        RenderFrameCaptureRequest{},
        diagnostics);
    ASSERT_NE(frame, nullptr);

    RenderScene scene;
    const RenderFrameApplyResult result =
        scene.ApplyFrameV5(*frame, database, resources.registry);
    ASSERT_TRUE(result.IsApplied());
    EXPECT_EQ(scene.GetAcceptedHeader().sequence, 77U);
    ASSERT_EQ(scene.GetObjectCount(), 1U);
    EXPECT_EQ(scene.GetObject(0).entityId, 42U);
    EXPECT_EQ(Vec3(scene.GetObject(0).worldMatrix[3]),
              (Vec3{4.0F, 0.0F, 0.0F}));
}

TEST(RenderSceneValidation,
     StaticFramesDoNoRetainedWorkAndOnePercentTransformDirtyUpdatesExactObject)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {8100},
        createInfo,
        {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});

    constexpr uint32 objectCount = 100;
    RenderSceneMutationAccumulator reset;
    reset.Begin(0, true);
    for (uint32 index = 0; index < objectCount; ++index)
    {
        RenderPrimitiveSnapshot primitive = MakePrimitive(
            mesh, {}, {static_cast<float32>(index), 0.0F, 0.0F});
        primitive.objectId = static_cast<uint64>(index) + 1U;
        primitive.source.entitySlot = index + 1U;
        ASSERT_TRUE(reset.UpsertPrimitive(std::move(primitive), true));
    }
    RenderSceneDatabase database;
    ASSERT_TRUE(database.Apply(reset.Build(1)).IsApplied());

    RenderScene scene;
    const auto firstFrame = MakeFramePacketV5(1, 1, 7, 3);
    ASSERT_NE(firstFrame, nullptr);
    const RenderFrameApplyResult initial =
        scene.ApplyFrameV5(*firstFrame, database, resources.registry);
    ASSERT_TRUE(initial.IsApplied());
    ASSERT_TRUE(initial.sceneMutated);
    EXPECT_TRUE(scene.IsFullGPUSceneMutation());
    EXPECT_EQ(scene.GetRetainedStats().fullRebuildCount, 1U);
    EXPECT_EQ(scene.GetRetainedStats().lastRebuiltObjectCount, objectCount);
    EXPECT_EQ(scene.GetMutationTotals().fullRebuildCount, 1U);
    EXPECT_EQ(scene.GetMutationTotals().incrementalCommitCount, 0U);
    EXPECT_EQ(scene.GetMutationTotals().rebuiltObjectCount, objectCount);
    EXPECT_EQ(scene.GetObjectCount(), objectCount);
    EXPECT_EQ(scene.GetDrawCount(), objectCount);
    const auto firstDraw = scene.CaptureDrawObjects();
    ASSERT_EQ(firstDraw.GetObject(0).previousWorldMatrixValid, 0u);
    scene.MarkAcceptedFrameRendered();

    // First reuse settles previous matrices once. The following reuse must be
    // a true static frame with no retained rebuild or GPU-scene mutation.
    const auto settleFrame = MakeFramePacketV5(2, 1, 7, 3);
    ASSERT_NE(settleFrame, nullptr);
    const RenderFrameApplyResult settled =
        scene.ApplyFrameV5(*settleFrame, database, resources.registry);
    ASSERT_TRUE(settled.IsApplied());
    ASSERT_TRUE(settled.sceneMutated);
    EXPECT_EQ(scene.GetAcceptedHeader().sequence, 2U);
    EXPECT_EQ(scene.GetViewFamily().frame.sequence, 2U);
    EXPECT_EQ(scene.GetViewFamily().identity.frameSequence, 2U);
    EXPECT_EQ(scene.GetGPUSceneChangedObjectIds().size(), objectCount);
    EXPECT_EQ(firstDraw.GetObject(0).previousWorldMatrixValid, 0u);
    EXPECT_EQ(scene.GetObject(0).previousWorldMatrixValid, 1u);
    scene.MarkAcceptedFrameRendered();
    const auto settledDraw = scene.CaptureDrawObjects();

    const RenderDrawPacketCacheStats beforeStatic =
        scene.GetDrawPacketCacheStats();
    const auto staticFrame = MakeFramePacketV5(3, 1, 7, 3);
    ASSERT_NE(staticFrame, nullptr);
    const RenderFrameApplyResult reused =
        scene.ApplyFrameV5(*staticFrame, database, resources.registry);
    ASSERT_TRUE(reused.IsApplied());
    EXPECT_FALSE(reused.sceneMutated);
    EXPECT_EQ(scene.GetObjects().data(), settledDraw.GetObjects().data());
    EXPECT_FALSE(scene.IsFullGPUSceneMutation());
    EXPECT_TRUE(scene.GetGPUSceneChangedObjectIds().empty());
    EXPECT_TRUE(scene.GetGPUSceneRemovedObjectIds().empty());
    EXPECT_EQ(scene.GetRetainedStats().staticReuseCount, 1U);
    EXPECT_EQ(scene.GetRetainedStats().lastRebuiltObjectCount, 0U);
    // The latest-only frame diagnostics may now describe this static frame,
    // but durable mutation evidence must retain the earlier full rebuild.
    EXPECT_EQ(scene.GetMutationTotals().fullRebuildCount, 1U);
    EXPECT_EQ(scene.GetMutationTotals().incrementalCommitCount, 0U);
    EXPECT_EQ(scene.GetMutationTotals().rebuiltObjectCount, objectCount);
    EXPECT_EQ(scene.GetDrawPacketCacheStats().packetBuildCount,
              beforeStatic.packetBuildCount);
    scene.MarkAcceptedFrameRendered();

    RenderPrimitiveSnapshot changed = MakePrimitive(
        mesh, {}, {25.0F, 4.0F, 0.0F});
    changed.objectId = 26;
    changed.source.entitySlot = 26;
    RenderSceneMutationAccumulator update;
    update.Begin(1);
    ASSERT_TRUE(update.UpsertPrimitive(std::move(changed)));
    ASSERT_TRUE(database.Apply(update.Build(2)).IsApplied());

    const RenderDrawPacketCacheStats beforeDirty =
        scene.GetDrawPacketCacheStats();
    const auto dirtyFrame = MakeFramePacketV5(4, 2, 7, 3);
    ASSERT_NE(dirtyFrame, nullptr);
    const RenderFrameApplyResult dirty =
        scene.ApplyFrameV5(*dirtyFrame, database, resources.registry);
    ASSERT_TRUE(dirty.IsApplied());
    EXPECT_TRUE(dirty.sceneMutated);
    EXPECT_EQ(scene.GetRetainedStats().incrementalUpdateCount, 1U);
    EXPECT_EQ(scene.GetRetainedStats().lastRebuiltObjectCount, 1U);
    EXPECT_EQ(scene.GetRetainedStats().lastRemovedObjectCount, 0U);
    EXPECT_EQ(scene.GetMutationTotals().incrementalCommitCount, 1U);
    EXPECT_EQ(scene.GetMutationTotals().rebuiltObjectCount, objectCount + 1U);
    EXPECT_EQ(scene.GetGPUSceneChangedObjectIds(),
              std::vector<uint64>({26U}));
    ASSERT_NE(scene.FindObject(26), nullptr);
    ASSERT_NE(settledDraw.FindObject(26), nullptr);
    EXPECT_NE(scene.FindObject(26), settledDraw.FindObject(26));
    EXPECT_FLOAT_EQ(settledDraw.FindObject(26)->worldMatrix[3].y, 0.0f);
    EXPECT_EQ(scene.FindObject(26)->objectRevision, 2U);
    EXPECT_EQ(Vec3(scene.FindObject(26)->worldMatrix[3]),
              (Vec3{25.0F, 4.0F, 0.0F}));
    const RenderDrawPacketCacheStats afterDirty =
        scene.GetDrawPacketCacheStats();
    EXPECT_EQ(afterDirty.entryCount, objectCount);
    EXPECT_EQ(afterDirty.packetBuildCount,
              beforeDirty.packetBuildCount);
    EXPECT_EQ(afterDirty.hitCount, beforeDirty.hitCount + 1U);
    EXPECT_EQ(afterDirty.GetInvalidationCount(
                  RenderDrawPacketCacheInvalidationReason::ObjectRevisionChanged),
              beforeDirty.GetInvalidationCount(
                  RenderDrawPacketCacheInvalidationReason::ObjectRevisionChanged));
    scene.MarkAcceptedFrameRendered();
    // A transform update needs one unmodified frame to settle the previous
    // position before the database can apply incremental swap removal.
    const auto poseFrame = MakeFramePacketV5(5, 2, 7, 3);
    ASSERT_NE(poseFrame, nullptr);
    ASSERT_TRUE(scene.ApplyFrameV5(*poseFrame, database, resources.registry).IsApplied());
    scene.MarkAcceptedFrameRendered();
    const auto beforeRemoval = scene.CaptureDrawObjects();
    const auto oldLastId = beforeRemoval.GetObject(objectCount - 1).entityId;
    const auto removedId = beforeRemoval.GetObject(0).entityId;
    RenderSceneMutationAccumulator remove;
    remove.Begin(2);
    ASSERT_TRUE(remove.RemovePrimitive(removedId));
    ASSERT_TRUE(database.Apply(remove.Build(3)).IsApplied());
    const auto removedFrame = MakeFramePacketV5(6, 3, 7, 3);
    ASSERT_NE(removedFrame, nullptr);
    ASSERT_TRUE(scene.ApplyFrameV5(*removedFrame, database, resources.registry).IsApplied());
    ASSERT_EQ(scene.GetPendingPresentedSceneReceipt().realizationMode,
              RenderSceneRealizationMode::Incremental);
    ASSERT_EQ(scene.GetObjectCount(), objectCount - 1);
    EXPECT_EQ(scene.FindObject(removedId), nullptr);
    EXPECT_EQ(beforeRemoval.FindObject(removedId), &beforeRemoval.GetObject(0));
    ASSERT_NE(scene.FindObject(oldLastId), nullptr);
    ASSERT_EQ(scene.FindObject(oldLastId)->meshBatches.size(), 1u);
    ASSERT_EQ(beforeRemoval.FindObject(oldLastId)->meshBatches.size(), 1u);
    EXPECT_EQ(scene.FindObject(oldLastId)->meshBatches[0].primitiveData, 0u);
    EXPECT_EQ(beforeRemoval.FindObject(oldLastId)->meshBatches[0].primitiveData, objectCount - 1);
    EXPECT_EQ(beforeRemoval.GetDrawCount(), objectCount);
}

TEST(RenderSceneValidation,
     SubmittedRasterWorkCannotOverwriteThePreviousPresentWatermark)
{
    RegistryFixture resources;
    RenderGraph graph;
    SceneRenderer renderer;
    V5FrameInput first = MakeFrame(101, 1, 1, false, {});
    ASSERT_NE(first.frame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(*first.frame, first.database, resources.registry).IsApplied());
    renderer.MarkAcceptedFramePresented();
    const auto prior = renderer.GetFrameDiagnostics().mutationEvidence;
    ASSERT_TRUE(prior.completion.available);
    ASSERT_EQ(101u, prior.completion.completedFrameSequence);
    const auto next = MakeFramePacketV5(102, 1, 1, 1, false);
    ASSERT_NE(next, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(*next, first.database, resources.registry).IsApplied());
    SceneRendererTestAccess::PublishSubmittedRasterWork(renderer, graph, 102u);
    ASSERT_EQ(renderer.GetFrameDiagnostics().gpuDrivenCullingStats.directRasterInstanceUploadBytes, 96u);
    const auto checkWatermark = [&]
    {
        ASSERT_TRUE(renderer.GetToolDiagnosticsSnapshot().frameDiagnosticsAvailable);
        for (const auto* frame : {&renderer.GetFrameDiagnostics(),
                                  &renderer.GetToolDiagnosticsSnapshot().frame})
        {
            const auto& evidence = frame->mutationEvidence;
            EXPECT_EQ(evidence.completion.completedFrameSequence, 101u);
            EXPECT_EQ(evidence.completion.completedPresentationCount, prior.completion.completedPresentationCount);
            EXPECT_EQ(evidence.completion.evidenceEpoch, prior.completion.evidenceEpoch);
            EXPECT_EQ(evidence.completion.saturated, prior.completion.saturated);
            EXPECT_EQ(evidence.directRasterOwnerCount, prior.directRasterOwnerCount);
            EXPECT_EQ(evidence.directRaster.instanceUploadBytes, prior.directRaster.instanceUploadBytes);
            EXPECT_EQ(evidence.presentedScene.completedPresentedFrameSequence, 101u);
        }
    };
    checkWatermark();
    renderer.DiscardUnpresentedFrame();
    checkWatermark();
}

TEST(RenderSceneValidation,
     MutationWatermarkFreezesAtThePresentedBoundaryAndRejectsDoNotReplaceIt)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {901}, createInfo, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    SceneRenderer renderer;

    V5FrameInput initial = MakeFrame(301, 1, 1, false, {MakePrimitive(mesh)});
    ASSERT_NE(initial.frame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *initial.frame, initial.database, resources.registry).IsApplied());
    EXPECT_FALSE(renderer.GetFrameDiagnostics().mutationEvidence.completion.available);

    renderer.MarkAcceptedFramePresented();
    const RenderMutationEvidenceDiagnostics presented =
        renderer.GetFrameDiagnostics().mutationEvidence;
    ASSERT_TRUE(presented.completion.available);
    EXPECT_EQ(1U, presented.completion.completedPresentationCount);
    EXPECT_EQ(301U, presented.completion.completedFrameSequence);
    EXPECT_EQ(1U, presented.completion.requiredSceneRevision);
    EXPECT_EQ(1U, presented.completion.appliedSceneRevision);
    EXPECT_EQ(1U, presented.scene.fullRebuildCount);
    ASSERT_TRUE(presented.presentedScene.IsValid());
    EXPECT_EQ(initial.database.GetInstanceId(),
              presented.presentedScene.databaseInstanceId);
    EXPECT_EQ(301U,
              presented.presentedScene.completedPresentedFrameSequence);
    EXPECT_EQ(0U, presented.presentedScene.baseSceneRevision);
    EXPECT_EQ(1U, presented.presentedScene.requiredSceneRevision);
    EXPECT_EQ(1U, presented.presentedScene.appliedSceneRevision);
    EXPECT_EQ(RenderSceneDatabaseTransition::FullReset,
              presented.presentedScene.databaseTransition);
    EXPECT_EQ(RenderSceneRealizationMode::FullRebuild,
              presented.presentedScene.realizationMode);
    EXPECT_EQ(1U,
              presented.presentedScene.mutations.primitives.upsertCount);
    EXPECT_EQ(1U,
              presented.presentedScene.mutations.particles.upsertCount);
    EXPECT_EQ(1U, presented.presentedScene.mutations.sky.upsertCount);
    EXPECT_EQ(1U,
              presented.presentedScene.mutations.environment.upsertCount);
    EXPECT_NE(0U, presented.presentedScene.canonicalMutationDigest);

    // Applying/recording a later static frame cannot replace the completed
    // watermark before that frame has actually crossed the present boundary.
    const std::unique_ptr<const RenderFramePacketV5> staticFrame =
        MakeFramePacketV5(302, 1, 1, 1, false);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *staticFrame, initial.database, resources.registry).IsApplied());
    EXPECT_EQ(renderer.GetFrameDiagnostics().mutationEvidence.completion.completedFrameSequence,
              presented.completion.completedFrameSequence);
    EXPECT_EQ(renderer.GetFrameDiagnostics().mutationEvidence.scene.fullRebuildCount,
              presented.scene.fullRebuildCount);
    EXPECT_EQ(renderer.GetFrameDiagnostics().mutationEvidence
                  .completion.completedPresentationCount,
              presented.completion.completedPresentationCount);
    EXPECT_EQ(renderer.GetFrameDiagnostics().mutationEvidence.presentedScene
                  .completedPresentedFrameSequence,
              presented.presentedScene.completedPresentedFrameSequence);

    const std::unique_ptr<const RenderFramePacketV5> rejectedFrame =
        MakeFramePacketV5(302, 1, 1, 1, false);
    EXPECT_EQ(renderer.ApplyFrameV5(
                  *rejectedFrame, initial.database, resources.registry).code,
              RenderFrameApplyCode::OutOfOrder);
    EXPECT_EQ(renderer.GetFrameDiagnostics().mutationEvidence.completion.completedFrameSequence,
              presented.completion.completedFrameSequence);
    EXPECT_EQ(renderer.GetFrameDiagnostics().mutationEvidence
                  .completion.completedPresentationCount,
              presented.completion.completedPresentationCount);

    renderer.MarkAcceptedFramePresented();
    const RenderMutationEvidenceDiagnostics staticPresented =
        renderer.GetFrameDiagnostics().mutationEvidence;
    EXPECT_EQ(302U, staticPresented.completion.completedFrameSequence);
    EXPECT_EQ(2U, staticPresented.completion.completedPresentationCount);
    EXPECT_EQ(presented.scene.fullRebuildCount,
              staticPresented.scene.fullRebuildCount);
    ASSERT_TRUE(staticPresented.presentedScene.IsValid());
    EXPECT_EQ(302U,
              staticPresented.presentedScene.completedPresentedFrameSequence);
    EXPECT_EQ(1U, staticPresented.presentedScene.baseSceneRevision);
    EXPECT_EQ(1U, staticPresented.presentedScene.appliedSceneRevision);
    EXPECT_EQ(RenderSceneDatabaseTransition::None,
              staticPresented.presentedScene.databaseTransition);
    EXPECT_EQ(RenderSceneRealizationMode::Incremental,
              staticPresented.presentedScene.realizationMode);
    EXPECT_TRUE(staticPresented.presentedScene.mutations.Empty());

    // A skipped accepted sequence still crosses exactly one completed
    // presentation boundary; no missed-frame inference is involved.
    const std::unique_ptr<const RenderFramePacketV5> skippedFrame =
        MakeFramePacketV5(304, 1, 1, 1, false);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *skippedFrame, initial.database, resources.registry).IsApplied());
    EXPECT_EQ(2U, renderer.GetFrameDiagnostics().mutationEvidence
                      .completion.completedPresentationCount);
    renderer.MarkAcceptedFramePresented();
    const RenderMutationEvidenceDiagnostics skippedPresented =
        renderer.GetFrameDiagnostics().mutationEvidence;
    EXPECT_EQ(304U, skippedPresented.completion.completedFrameSequence);
    EXPECT_EQ(3U, skippedPresented.completion.completedPresentationCount);
    EXPECT_EQ(RenderSceneRealizationMode::StaticReuse,
              skippedPresented.presentedScene.realizationMode);
}

TEST(RenderSceneValidation,
     PresentedSceneReceiptAllowsRequiredRevisionBehindAppliedRevision)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {902}, createInfo, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});

    RenderSceneMutationAccumulator reset;
    reset.Begin(0, true);
    RenderPrimitiveSnapshot primitive = MakePrimitive(mesh);
    ASSERT_TRUE(reset.UpsertPrimitive(primitive, true));
    RenderSceneDatabase database;
    ASSERT_TRUE(database.Apply(reset.Build(1)).IsApplied());

    SceneRenderer renderer;
    const auto initialFrame = MakeFramePacketV5(401, 1, 1, 1);
    ASSERT_NE(initialFrame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *initialFrame, database, resources.registry).IsApplied());
    renderer.MarkAcceptedFramePresented();

    const auto settleFrame = MakeFramePacketV5(402, 1, 1, 1);
    ASSERT_NE(settleFrame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *settleFrame, database, resources.registry).IsApplied());
    renderer.MarkAcceptedFramePresented();

    primitive.sortKey = 2;
    RenderSceneMutationAccumulator second;
    second.Begin(1);
    ASSERT_TRUE(second.UpsertPrimitive(primitive));
    ASSERT_TRUE(database.Apply(second.Build(2)).IsApplied());
    primitive.sortKey = 3;
    RenderSceneMutationAccumulator third;
    third.Begin(2);
    ASSERT_TRUE(third.UpsertPrimitive(primitive));
    ASSERT_TRUE(database.Apply(third.Build(3)).IsApplied());

    const auto laggingFrame = MakeFramePacketV5(403, 2, 1, 1);
    ASSERT_NE(laggingFrame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *laggingFrame, database, resources.registry).IsApplied());

    const RenderPresentedSceneReceipt beforePresent =
        renderer.GetFrameDiagnostics().mutationEvidence.presentedScene;
    ASSERT_TRUE(beforePresent.IsValid());
    EXPECT_EQ(402U, beforePresent.completedPresentedFrameSequence);

    renderer.MarkAcceptedFramePresented();
    const RenderPresentedSceneReceipt receipt =
        renderer.GetFrameDiagnostics().mutationEvidence.presentedScene;
    ASSERT_TRUE(receipt.IsValid());
    EXPECT_EQ(403U, receipt.completedPresentedFrameSequence);
    EXPECT_EQ(2U, receipt.requiredSceneRevision);
    EXPECT_EQ(1U, receipt.baseSceneRevision);
    EXPECT_EQ(3U, receipt.appliedSceneRevision);
    EXPECT_EQ(RenderSceneDatabaseTransition::Incremental,
              receipt.databaseTransition);
    EXPECT_EQ(RenderSceneRealizationMode::Incremental,
              receipt.realizationMode);
    EXPECT_EQ(2U, receipt.mutations.primitives.upsertCount);
    EXPECT_EQ(0U, receipt.mutations.primitives.removeCount);
}

TEST(RenderSceneValidation,
     AbandonedAppliedFrameCarriesMutationsIntoNextStaticPresentation)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {903}, createInfo, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});

    RenderSceneMutationAccumulator reset;
    reset.Begin(0, true);
    ASSERT_TRUE(reset.UpsertPrimitive(MakePrimitive(mesh), true));
    reset.UpsertSky(RenderSkySnapshot{});
    RenderSceneDatabase database;
    ASSERT_TRUE(database.Apply(reset.Build(1)).IsApplied());

    SceneRenderer renderer;
    const auto initialFrame = MakeFramePacketV5(501, 1, 1, 1);
    ASSERT_NE(initialFrame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *initialFrame, database, resources.registry).IsApplied());
    renderer.MarkAcceptedFramePresented();

    const auto settleFrame = MakeFramePacketV5(502, 1, 1, 1);
    ASSERT_NE(settleFrame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *settleFrame, database, resources.registry).IsApplied());
    renderer.MarkAcceptedFramePresented();
    ASSERT_EQ(502U, renderer.GetFrameDiagnostics().mutationEvidence
                        .presentedScene.completedPresentedFrameSequence);

    RenderSkySnapshot changedSky;
    changedSky.intensity = 2.0F;
    RenderSceneMutationAccumulator update;
    update.Begin(1);
    update.UpsertSky(changedSky);
    ASSERT_TRUE(database.Apply(update.Build(2)).IsApplied());

    // This candidate reaches retained Scene Apply but is abandoned before the
    // successful Present boundary. Completed evidence and its database
    // watermark must remain at revision 1.
    const auto abandonedFrame = MakeFramePacketV5(503, 2, 1, 1);
    ASSERT_NE(abandonedFrame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *abandonedFrame, database, resources.registry).IsApplied());
    EXPECT_EQ(502U, renderer.GetFrameDiagnostics().mutationEvidence
                        .presentedScene.completedPresentedFrameSequence);

    const auto retryFrame = MakeFramePacketV5(504, 2, 1, 1);
    ASSERT_NE(retryFrame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *retryFrame, database, resources.registry).IsApplied());
    const RenderPresentedSceneReceipt& pending =
        renderer.GetRenderScene().GetPendingPresentedSceneReceipt();
    EXPECT_FALSE(pending.available);
    ASSERT_TRUE(pending.IsStructurallyValid());
    EXPECT_EQ(1U, pending.baseSceneRevision);
    EXPECT_EQ(2U, pending.requiredSceneRevision);
    EXPECT_EQ(2U, pending.appliedSceneRevision);
    EXPECT_EQ(RenderSceneDatabaseTransition::Incremental,
              pending.databaseTransition);
    EXPECT_EQ(RenderSceneRealizationMode::StaticReuse,
              pending.realizationMode);
    EXPECT_EQ(1U, pending.mutations.sky.upsertCount);

    renderer.MarkAcceptedFramePresented();
    const RenderPresentedSceneReceipt retried =
        renderer.GetFrameDiagnostics().mutationEvidence.presentedScene;
    ASSERT_TRUE(retried.IsValid());
    EXPECT_EQ(504U, retried.completedPresentedFrameSequence);
    EXPECT_EQ(1U, retried.baseSceneRevision);
    EXPECT_EQ(2U, retried.appliedSceneRevision);
    EXPECT_EQ(RenderSceneDatabaseTransition::Incremental,
              retried.databaseTransition);
    EXPECT_EQ(RenderSceneRealizationMode::StaticReuse,
              retried.realizationMode);
    EXPECT_EQ(1U, retried.mutations.sky.upsertCount);

    const auto afterCommitFrame = MakeFramePacketV5(505, 2, 1, 1);
    ASSERT_NE(afterCommitFrame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *afterCommitFrame, database, resources.registry).IsApplied());
    renderer.MarkAcceptedFramePresented();
    const RenderPresentedSceneReceipt afterCommit =
        renderer.GetFrameDiagnostics().mutationEvidence.presentedScene;
    ASSERT_TRUE(afterCommit.IsValid());
    EXPECT_EQ(2U, afterCommit.baseSceneRevision);
    EXPECT_EQ(RenderSceneDatabaseTransition::None,
              afterCommit.databaseTransition);
    EXPECT_TRUE(afterCommit.mutations.Empty());
}

TEST(RenderSceneValidation,
     UnpresentedFrameKeepsLastPresentedHistoryAndEvidenceUntilRecovery)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {904}, createInfo, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    SceneRenderer renderer;

    V5FrameInput first = MakeFrame(
        601,
        1,
        1,
        false,
        {MakePrimitive(mesh, {}, {1.0F, 0.0F, 0.0F})});
    ASSERT_NE(first.frame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *first.frame, first.database, resources.registry).IsApplied());
    EXPECT_EQ(nullptr,
              RenderSceneTestAccess::FindObjectMotionHistory(renderer.GetRenderScene(), 42));
    renderer.MarkAcceptedFramePresented();
    const Mat4* firstPresented =
        RenderSceneTestAccess::FindObjectMotionHistory(renderer.GetRenderScene(), 42);
    ASSERT_NE(firstPresented, nullptr);
    EXPECT_FLOAT_EQ((*firstPresented)[3].x, 1.0F);
    ASSERT_EQ(renderer.GetLastPresentedFrameSequence(), 601U);
    ASSERT_EQ(renderer.GetFrameDiagnostics().mutationEvidence.presentedScene
                  .completedPresentedFrameSequence,
              601U);

    V5FrameInput abandoned = MakeFrame(
        602,
        1,
        1,
        false,
        {MakePrimitive(mesh, {}, {2.0F, 0.0F, 0.0F})});
    ASSERT_NE(abandoned.frame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *abandoned.frame, abandoned.database, resources.registry).IsApplied());
    renderer.DiscardUnpresentedFrame();
    EXPECT_EQ(renderer.GetLastPresentedFrameSequence(), 601U);
    EXPECT_EQ(renderer.GetFrameDiagnostics().mutationEvidence.presentedScene
                  .completedPresentedFrameSequence,
              601U);
    const Mat4* afterAbandonedApply =
        RenderSceneTestAccess::FindObjectMotionHistory(renderer.GetRenderScene(), 42);
    ASSERT_NE(afterAbandonedApply, nullptr);
    EXPECT_FLOAT_EQ((*afterAbandonedApply)[3].x, 1.0F);

    V5FrameInput retry = MakeFrame(
        603,
        1,
        1,
        false,
        {MakePrimitive(mesh, {}, {3.0F, 0.0F, 0.0F})});
    ASSERT_NE(retry.frame, nullptr);
    const RenderFrameApplyResult recovery = renderer.ApplyFrameV5(
        *retry.frame, retry.database, resources.registry);
    ASSERT_TRUE(recovery.IsApplied());
    EXPECT_TRUE(recovery.temporalHistoryReset);
    const Mat4* beforeRetryPresent =
        RenderSceneTestAccess::FindObjectMotionHistory(renderer.GetRenderScene(), 42);
    ASSERT_NE(beforeRetryPresent, nullptr);
    EXPECT_FLOAT_EQ((*beforeRetryPresent)[3].x, 1.0F);

    renderer.MarkAcceptedFramePresented();
    const Mat4* retryPresented =
        RenderSceneTestAccess::FindObjectMotionHistory(renderer.GetRenderScene(), 42);
    ASSERT_NE(retryPresented, nullptr);
    EXPECT_FLOAT_EQ((*retryPresented)[3].x, 3.0F);
    EXPECT_EQ(renderer.GetLastPresentedFrameSequence(), 603U);
    EXPECT_EQ(renderer.GetFrameDiagnostics().mutationEvidence.presentedScene
                  .completedPresentedFrameSequence,
              603U);
}

TEST(RenderSceneValidation,
     ObjectMotionHistoryDoesNotAdvanceOnRejectedPhysicalPresentation)
{
    ScopedRenderSceneTestLog log;
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {906}, createInfo, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    SceneRenderer renderer;

    V5FrameInput first = MakeFrame(
        701,
        1,
        1,
        false,
        {MakePrimitive(mesh, {}, {1.0F, 0.0F, 0.0F})});
    ASSERT_NE(first.frame, nullptr);
    ASSERT_TRUE(
        renderer.ApplyFrameV5(*first.frame, first.database, resources.registry)
            .IsApplied());
    renderer.MarkAcceptedFramePresented();
    const Mat4* firstPresented =
        RenderSceneTestAccess::FindObjectMotionHistory(renderer.GetRenderScene(), 42);
    ASSERT_NE(firstPresented, nullptr);
    EXPECT_FLOAT_EQ((*firstPresented)[3].x, 1.0F);

    V5FrameInput rejected = MakeFrame(
        702,
        1,
        1,
        false,
        {MakePrimitive(mesh, {}, {2.0F, 0.0F, 0.0F})});
    ASSERT_NE(rejected.frame, nullptr);
    ASSERT_TRUE(
        renderer.ApplyFrameV5(*rejected.frame, rejected.database, resources.registry)
            .IsApplied());
    renderer.MarkAcceptedFramePresented(false);
    // The image reached the platform, but the rejected submission cannot
    // advance the scene mutation baseline used by a later qualified frame.
    EXPECT_FALSE(renderer.GetFrameDiagnostics().mutationEvidence.presentedScene.IsValid());
    EXPECT_EQ(renderer.GetLastPresentedFrameSequence(), 702U);
    const Mat4* afterRejected =
        RenderSceneTestAccess::FindObjectMotionHistory(renderer.GetRenderScene(), 42);
    ASSERT_NE(afterRejected, nullptr);
    EXPECT_FLOAT_EQ((*afterRejected)[3].x, 1.0F);
}

namespace
{
    // Physical table slots and generations may differ after swap removal.
    // Resolve the owning primitive locally, then compare the payload by ID.
    void CheckMotionMirror(const SceneRenderer& renderer, const RenderObject& expected)
    {
        const auto& mirror = SceneRendererTestAccess::GetCommittedGPUScene(renderer);
        const auto matches = [&](const auto& row)
        {
            return HasGPUSceneRowFlag(row.header.flags, GPUSceneRowFlags::Live) &&
                   UnpackGPUSceneUint64(row.header.objectId) == expected.entityId;
        };
        const auto& rows = mirror.primitives;
        ASSERT_EQ(std::count_if(rows.begin(), rows.end(), matches), 1);
        const auto p = std::find_if(rows.begin(), rows.end(), matches);
        EXPECT_EQ(p->drawCount, expected.meshBatches.size());
        EXPECT_EQ(p->primitiveFlags, expected.flags);
        EXPECT_EQ(p->layerMask, expected.layerMask);
        EXPECT_EQ(UnpackGPUSceneUint64(p->sortKey), expected.sortKey);
        ASSERT_LT(p->transform.slot, mirror.transforms.size());
        const auto& transform = mirror.transforms[p->transform.slot];
        EXPECT_TRUE(matches(transform));
        EXPECT_EQ(transform.header.generation, p->transform.generation);
        EXPECT_EQ(HasGPUSceneTransformFlag(transform.transformFlags,
                      GPUSceneTransformFlags::PreviousWorldFromLocalValid),
                  expected.previousWorldMatrixValid != 0);
        EXPECT_EQ(transform.worldFromLocal.rows[0].w, expected.worldMatrix[3].x);
        EXPECT_EQ(transform.previousWorldFromLocal.rows[0].w, expected.previousWorldMatrix[3].x);
        ASSERT_LT(p->bounds.slot, mirror.bounds.size());
        const auto& bounds = mirror.bounds[p->bounds.slot];
        EXPECT_TRUE(matches(bounds));
        EXPECT_EQ(bounds.header.generation, p->bounds.generation);
        EXPECT_EQ(bounds.minimum.x, expected.bounds.GetMin().x);
        EXPECT_EQ(bounds.maximum.x, expected.bounds.GetMax().x);
        for (uint32 i = 0; i < p->drawCount; ++i)
        {
            ASSERT_LT(p->firstDraw.slot + i, mirror.draws.size());
            const auto& draw = mirror.draws[p->firstDraw.slot + i];
            EXPECT_TRUE(matches(draw));
            EXPECT_EQ(draw.header.generation, p->firstDraw.generation);
            EXPECT_EQ(draw.primitive.slot, static_cast<uint32>(p - rows.begin()));
            EXPECT_EQ(draw.primitive.generation, p->header.generation);
            ASSERT_LT(draw.geometry.slot, mirror.geometries.size());
            const auto& geometry = mirror.geometries[draw.geometry.slot];
            EXPECT_TRUE(matches(geometry));
            EXPECT_EQ(geometry.header.generation, draw.geometry.generation);
            EXPECT_EQ(geometry.resourceSlot, expected.mesh.slot);
            EXPECT_EQ(geometry.resourceGeneration, expected.mesh.generation);
            ASSERT_LT(draw.material.slot, mirror.materials.size());
            EXPECT_TRUE(matches(mirror.materials[draw.material.slot]));
            EXPECT_EQ(mirror.materials[draw.material.slot].header.generation, draw.material.generation);
        }
    }

    void CompareMotionRealizations(const SceneRenderer& incremental, const SceneRenderer& full)
    {
        const auto& actual = incremental.GetRenderScene();
        const auto& oracle = full.GetRenderScene();
        ASSERT_TRUE(oracle.IsFullGPUSceneMutation());
        ASSERT_EQ(actual.GetObjectCount(), oracle.GetObjectCount());
        EXPECT_EQ(actual.GetDrawCount(), oracle.GetDrawCount());
        EXPECT_EQ(actual.GetView().viewProjectionMatrix, oracle.GetView().viewProjectionMatrix);
        EXPECT_EQ(actual.GetLastRenderedView().cameraPosition, oracle.GetLastRenderedView().cameraPosition);
        EXPECT_EQ(actual.GetSky().intensity, oracle.GetSky().intensity);
        ASSERT_EQ(actual.GetLightCount(), oracle.GetLightCount());
        if (actual.GetLightCount() == 1U)
            EXPECT_EQ(actual.GetLight(0).intensity, oracle.GetLight(0).intensity);
        const auto& receipt = actual.GetPendingPresentedSceneReceipt();
        const auto& reference = oracle.GetPendingPresentedSceneReceipt();
        ASSERT_TRUE(receipt.IsStructurallyValid());
        ASSERT_TRUE(reference.IsStructurallyValid());
        EXPECT_EQ(receipt.baseSceneRevision, reference.baseSceneRevision);
        EXPECT_EQ(receipt.appliedSceneRevision, reference.appliedSceneRevision);
        EXPECT_EQ(receipt.databaseTransition, reference.databaseTransition);
        EXPECT_EQ(receipt.canonicalMutationDigest, reference.canonicalMutationDigest);
        EXPECT_EQ(receipt.mutations.primitives.upsertCount, reference.mutations.primitives.upsertCount);
        EXPECT_EQ(receipt.mutations.primitives.removeCount, reference.mutations.primitives.removeCount);
        for (const auto& expected : oracle.GetObjects())
        {
            SCOPED_TRACE(expected.entityId);
            const auto* object = actual.FindObject(expected.entityId);
            ASSERT_NE(object, nullptr);
            EXPECT_EQ(object->worldMatrix, expected.worldMatrix);
            EXPECT_EQ(object->normalMatrix, expected.normalMatrix);
            EXPECT_EQ(object->previousWorldMatrix, expected.previousWorldMatrix);
            EXPECT_EQ(object->previousWorldMatrixValid, expected.previousWorldMatrixValid);
            EXPECT_EQ(object->objectRevision, expected.objectRevision);
            EXPECT_EQ(object->mesh, expected.mesh);
            EXPECT_EQ(object->meshContentRevision, expected.meshContentRevision);
            EXPECT_EQ(object->material, expected.material);
            EXPECT_EQ(object->skinningMatrices, expected.skinningMatrices);
            EXPECT_EQ(object->skinningPalette.poseSequence, expected.skinningPalette.poseSequence);
            EXPECT_EQ(object->previousSkinningMatrices, expected.previousSkinningMatrices);
            EXPECT_EQ(object->previousSkinningPaletteValid, expected.previousSkinningPaletteValid);
            EXPECT_EQ(object->previousSkinningPalette.poseSequence,
                      expected.previousSkinningPalette.poseSequence);
            EXPECT_EQ(object->HasValidPreviousSkinningPalette(), expected.HasValidPreviousSkinningPalette());
            for (const auto& batch : object->meshBatches)
            {
                ASSERT_LT(batch.primitiveData, actual.GetObjectCount());
                EXPECT_EQ(&actual.GetObject(batch.primitiveData), object);
                EXPECT_EQ(batch.objectId, expected.entityId);
            }
            CheckMotionMirror(incremental, expected);
            CheckMotionMirror(full, expected);
        }
    }
}

TEST(RenderSceneValidation,
     DiscardedDiscontinuityRestoresPresentedMotionOnStaticAndUnrelatedRetries)
{
    for (const bool moveOther : {false, true})
    {
        SCOPED_TRACE(moveOther);
        RegistryFixture resources;
        MeshUploadCreateInfo info;
        info.indexCount = 3;
        const auto mesh = resources.AddMeshWithMetadata(
            {927}, info, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
        const auto actor = [&](uint64 pose)
        {
            const auto x = static_cast<float32>(pose);
            auto object = MakeSkinnedPrimitive(mesh, x, pose);
            object.worldTransform[3].x = x;
            object.previousWorldTransform[3].x = -99.0F;
            object.boundsMin.x += x;
            object.boundsMax.x += x;
            return object;
        };
        auto other = MakePrimitive(mesh, {}, {10, 0, 0});
        other.objectId = other.source.entitySlot = 43;
        auto first = MakeFrame(101, 1, 1, false, {actor(1), other});
        ASSERT_NE(first.frame, nullptr);
        auto& database = first.database;
        SceneRenderer renderer;
        const auto& scene = renderer.GetRenderScene();
        ASSERT_TRUE(renderer.ApplyFrameV5(*first.frame, database, resources.registry).IsApplied());
        renderer.MarkAcceptedFramePresented();

        RenderSceneMutationAccumulator update;
        update.Begin(1);
        ASSERT_TRUE(update.UpsertPrimitive(actor(2)));
        ASSERT_TRUE(database.Apply(update.Build(2)).IsApplied());
        const auto reset = MakeFramePacketV5(102, 2, 1, 1, true);
        ASSERT_NE(reset, nullptr);
        ASSERT_TRUE(renderer.ApplyFrameV5(*reset, database, resources.registry).IsApplied());
        ASSERT_TRUE(scene.IsTemporalHistoryReset());
        ASSERT_NE(scene.FindObject(42), nullptr);
        ASSERT_EQ(scene.FindObject(42)->previousWorldMatrixValid, 0U);
        ASSERT_FALSE(scene.FindObject(42)->HasValidPreviousSkinningPalette());
        CheckMotionMirror(renderer, *scene.FindObject(42));
        renderer.DiscardUnpresentedFrame();
        ASSERT_EQ(renderer.GetLastPresentedFrameSequence(), 101U);
        if (moveOther)
        {
            other.worldTransform[3].x = 11.0F;
            other.boundsMin.x += 1.0F;
            other.boundsMax.x += 1.0F;
        }
        const auto retry = moveOther
            ? ApplyPersistentPrimitive(renderer, database, resources.registry, 103, other)
            : ApplyPersistentStaticFrame(renderer, database, resources.registry, 103);
        ASSERT_TRUE(retry.IsApplied());
        EXPECT_EQ(retry.lastRenderedSequence, 101U);
        EXPECT_EQ(retry.sequenceGap, 1U);
        // The view coordinator can reset on a gap. Object history still
        // refers to the last qualified pose in this continuous world.
        EXPECT_FALSE(scene.IsTemporalHistoryReset());
        ASSERT_NE(scene.FindObject(43), nullptr);
        EXPECT_EQ(scene.FindObject(43)->previousWorldMatrixValid, 1U);
        EXPECT_EQ(scene.FindObject(43)->previousWorldMatrix[3].x, 10.0F);
        CheckMotionMirror(renderer, *scene.FindObject(43));
        const auto verify = [&](uint64 sequence, uint64 pose)
        {
            SCOPED_TRACE(sequence);
            const auto& publication = renderer.GetGPUScenePublicationStats();
            ASSERT_TRUE(publication.complete);
            ASSERT_EQ(publication.committedSourceSequence, sequence);
            const auto* object = scene.FindObject(42);
            ASSERT_NE(object, nullptr);
            EXPECT_EQ(object->worldMatrix[3].x, static_cast<float32>(pose));
            EXPECT_EQ(object->previousWorldMatrixValid, 1U);
            EXPECT_EQ(object->previousWorldMatrix[3].x, static_cast<float32>(pose - 1));
            EXPECT_EQ(object->skinningPalette.poseSequence, pose);
            EXPECT_TRUE(object->HasValidPreviousSkinningPalette());
            EXPECT_EQ(object->previousSkinningPalette.poseSequence, pose - 1);
            if (!object->previousSkinningMatrices.empty())
                EXPECT_EQ(object->previousSkinningMatrices[0][3].x, static_cast<float32>(pose - 1));
            // Check the expected history independently of the retained row.
            auto expected = *object;
            expected.previousWorldMatrixValid = 1;
            expected.previousWorldMatrix = actor(pose - 1).worldTransform;
            CheckMotionMirror(renderer, expected);
        };
        verify(103, 2);
        renderer.MarkAcceptedFramePresented();
        const auto fullCount = renderer.GetGPUScenePublicationStats().mutationTotals.fullPublicationCount;
        for (uint64 sequence : {104U, 105U})
        {
            ASSERT_TRUE(ApplyPersistentPrimitive(renderer, database, resources.registry,
                                                  sequence, actor(sequence - 101)).IsApplied());
            EXPECT_FALSE(scene.IsFullGPUSceneMutation());
            EXPECT_EQ(scene.GetRetainedStats().lastRebuiltObjectCount, 1U);
            EXPECT_EQ(renderer.GetGPUScenePublicationStats().mutationTotals.fullPublicationCount,
                      fullCount);
            verify(sequence, sequence - 101);
            renderer.MarkAcceptedFramePresented();
        }
    }
}

TEST(RenderSceneValidation,
     ContinuousMotionMatchesForcedFullRealizationAcrossSettleAndGenerationChanges)
{
    ScopedRenderSceneTestLog log;
    RegistryFixture resources;
    MeshUploadCreateInfo info;
    info.indexCount = 3;
    const auto mesh = resources.AddMeshWithMetadata(
        {925}, info, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    RenderSceneDatabase database;
    auto incremental = std::make_unique<SceneRenderer>();
    auto full = std::make_unique<SceneRenderer>();
    const auto& scene = incremental->GetRenderScene();
    const auto primitive = [&](uint64 id, float x)
    {
        auto object = id == 10 || id == 110
            ? MakeSkinnedPrimitive(mesh, x, static_cast<uint64>(x))
            : MakePrimitive(mesh);
        object.objectId = id;
        object.source.entitySlot = static_cast<uint32>(id == 110 ? 10 : id);
        object.source.entityGeneration = id == 110 ? 2U : 1U;
        object.worldTransform[3].x = x;
        object.previousWorldTransform[3].x = -99.0F; // never a presented input
        object.boundsMin.x = x - 1.0F;
        object.boundsMax.x = x + 1.0F;
        return object;
    };
    const auto move = [&](uint64 id, float x)
    {
        RenderSceneMutationAccumulator update;
        update.Begin(database.GetRevision());
        ASSERT_TRUE(update.UpsertPrimitive(primitive(id, x)));
        ASSERT_TRUE(database.Apply(update.Build(database.GetRevision() + 1)).IsApplied());
    };
    enum class Outcome : uint8 { Present, Discard, Reject };
    uint64 physical = 0;
    uint64 qualified = 0;
    uint64 revision = 0;
    const auto step = [&](uint64 sequence, std::vector<uint64> changed,
                          std::vector<uint64> removed = {}, Outcome outcome = Outcome::Present)
    {
        SCOPED_TRACE(sequence);
        const bool reset = !qualified || physical != qualified;
        const auto frame = MakeFramePacketV5(sequence, database.GetRevision(), 1, 1, false,
                                             static_cast<float32>(sequence));
        ASSERT_NE(frame, nullptr);
        const auto before = incremental->GetGPUScenePublicationStats().mutationTotals;
        RenderSceneTestAccess::ForceFullRealization(full->GetRenderScene(), mesh, resources.registry);
        for (auto* renderer : {incremental.get(), full.get()})
        {
            const auto result = renderer->ApplyFrameV5(*frame, database, resources.registry);
            ASSERT_TRUE(result.IsApplied());
            EXPECT_EQ(result.lastRenderedSequence, physical);
            EXPECT_EQ(result.sequenceGap, physical ? sequence - physical - 1U : 0U);
            EXPECT_EQ(renderer->GetRenderScene().IsTemporalHistoryReset(), reset);
            EXPECT_EQ(renderer->GetRenderScene().GetPendingPresentedSceneReceipt().baseSceneRevision,
                      revision);
            const auto& publication = renderer->GetGPUScenePublicationStats();
            ASSERT_EQ(publication.failureReason, GPUScenePublicationFailureReason::None);
            ASSERT_TRUE(publication.complete);
            ASSERT_EQ(publication.committedSourceSequence, sequence);
        }
        CompareMotionRealizations(*incremental, *full);
        const auto& stats = incremental->GetGPUScenePublicationStats();
        EXPECT_EQ(scene.IsFullGPUSceneMutation(), reset);
        EXPECT_EQ(stats.mutationTotals.fullPublicationCount,
                  before.fullPublicationCount + (reset ? 1U : 0U));
        if (!reset)
        {
            auto dirty = scene.GetGPUSceneChangedObjectIds();
            auto erased = scene.GetGPUSceneRemovedObjectIds();
            std::sort(dirty.begin(), dirty.end());
            std::sort(erased.begin(), erased.end());
            EXPECT_EQ(dirty, changed);
            EXPECT_EQ(erased, removed);
            EXPECT_EQ(stats.candidateObjectCount, changed.size());
            EXPECT_EQ(stats.removeCount, removed.size());
            for (const auto id : erased)
                EXPECT_FALSE(std::binary_search(dirty.begin(), dirty.end(), id));
        }
        for (auto* renderer : {incremental.get(), full.get()})
        {
            if (outcome == Outcome::Discard)
                renderer->DiscardUnpresentedFrame();
            else
                renderer->MarkAcceptedFramePresented(outcome == Outcome::Present);
        }
        if (outcome != Outcome::Discard)
            physical = sequence;
        if (outcome == Outcome::Present)
        {
            qualified = sequence;
            revision = database.GetRevision();
        }
        EXPECT_EQ(incremental->GetLastPresentedFrameSequence(), physical);
        EXPECT_EQ(scene.GetLastRenderedView().cameraPosition.x, static_cast<float32>(qualified));
    };

    RenderSceneMutationAccumulator initial;
    initial.Begin(0, true);
    for (const uint64 id : {10U, 20U, 30U})
        ASSERT_TRUE(initial.UpsertPrimitive(primitive(id, static_cast<float>(id)), true));
    ASSERT_TRUE(database.Apply(initial.Build(1)).IsApplied());
    step(1, {});
    move(10, 11);
    step(2, {10, 20, 30}); // first-frame invalid transforms also need settling
    const auto frozen = scene.CaptureDrawObjects();
    move(10, 12);
    step(3, {10});
    ASSERT_NE(scene.FindObject(10), nullptr);
    EXPECT_EQ(scene.FindObject(10)->previousWorldMatrix[3].x, 11.0F);
    move(20, 21);
    step(4, {10, 20});
    EXPECT_EQ(scene.FindObject(10)->previousWorldMatrix[3].x, 12.0F);
    RenderLightSnapshot light;
    light.lightId = 88;
    light.source = {.sceneRuntimeId = 1, .entitySlot = 88, .entityGeneration = 1};
    light.type = RenderLightType::Point;
    light.intensityUnit = RenderLightIntensityUnit::Lumen;
    light.intensity = 12.5663706144F;
    RenderSceneMutationAccumulator lighting;
    lighting.Begin(database.GetRevision());
    ASSERT_TRUE(lighting.UpsertLight(light, true));
    ASSERT_TRUE(database.Apply(lighting.Build(database.GetRevision() + 1)).IsApplied());
    step(5, {20});
    EXPECT_EQ(scene.GetRetainedStats().lastRebuiltObjectCount, 0U);
    step(6, {}); // camera only
    move(10, 13);
    step(7, {10});
    RenderSceneMutationAccumulator replace;
    replace.Begin(database.GetRevision());
    ASSERT_TRUE(replace.RemovePrimitive(10));
    ASSERT_TRUE(replace.UpsertPrimitive(primitive(110, 14), true));
    ASSERT_TRUE(database.Apply(replace.Build(database.GetRevision() + 1)).IsApplied());
    step(8, {110}, {10});
    EXPECT_EQ(scene.FindObject(10), nullptr);
    ASSERT_NE(scene.FindObject(110), nullptr);
    EXPECT_EQ(scene.FindObject(110)->previousWorldMatrixValid, 0U);
    ASSERT_NE(frozen.FindObject(10), nullptr);
    EXPECT_EQ(frozen.FindObject(10)->worldMatrix[3].x, 11.0F);
    EXPECT_EQ(frozen.FindObject(10)->previousSkinningPalette.poseSequence, 11U);
    EXPECT_EQ(frozen.FindObject(110), nullptr);
    RenderSceneMutationAccumulator sky;
    sky.Begin(database.GetRevision());
    RenderSkySnapshot changedSky;
    changedSky.intensity = 2.0F;
    sky.UpsertSky(changedSky);
    ASSERT_TRUE(database.Apply(sky.Build(database.GetRevision() + 1)).IsApplied());
    step(9, {110});
    step(10, {});

    move(20, 22);
    step(11, {20}, {}, Outcome::Discard);
    move(30, 31);
    step(13, {30});
    ASSERT_NE(scene.FindObject(20), nullptr);
    EXPECT_EQ(scene.FindObject(20)->previousWorldMatrix[3].x, 21.0F);
    move(30, 32);
    step(14, {20, 30});
    move(20, 23);
    step(15, {20, 30}, {}, Outcome::Reject);
    step(16, {}); // physical Present without qualification forces a fresh baseline
    step(17, {20, 30, 110});
    step(18, {});
}

TEST(RenderSceneValidation,
     FailedMotionApplyPreservesSettleAndFailedGPUScenePublishRetriesFromRetainedState)
{
    RegistryFixture resources;
    MeshUploadCreateInfo info;
    info.indexCount = 3;
    const auto mesh = resources.AddMeshWithMetadata(
        {926}, info, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    SceneRenderer renderer;
    auto other = MakePrimitive(mesh, {}, {20, 0, 0});
    other.objectId = 43;
    other.source.entitySlot = 43;
    auto first = MakeFrame(1, 1, 1, false, {MakePrimitive(mesh, {}, {1, 0, 0}), other});
    ASSERT_NE(first.frame, nullptr);
    auto& database = first.database;
    const auto& scene = renderer.GetRenderScene();
    ASSERT_TRUE(renderer.ApplyFrameV5(*first.frame, database, resources.registry).IsApplied());
    renderer.MarkAcceptedFramePresented();
    ASSERT_TRUE(ApplyPersistentStaticFrame(renderer, database, resources.registry, 2).IsApplied());
    renderer.MarkAcceptedFramePresented();
    ASSERT_TRUE(ApplyPersistentPrimitive(renderer, database, resources.registry, 3,
                                         MakePrimitive(mesh, {}, {2, 0, 0})).IsApplied());
    renderer.MarkAcceptedFramePresented();
    const auto frozen = scene.CaptureDrawObjects();
    const auto before = renderer.GetGPUScenePublicationStats();
    const auto retained = scene.GetRetainedStats();
    auto stale = other;
    ++stale.mesh.generation;
    EXPECT_EQ(ApplyPersistentPrimitive(renderer, database, resources.registry, 4, stale).code,
              RenderFrameApplyCode::StaleRequiredHandle);
    EXPECT_EQ(scene.GetAcceptedHeader().sequence, 3U);
    EXPECT_EQ(scene.GetLastRenderedFrameSequence(), 3U);
    EXPECT_EQ(scene.GetRetainedStats().appliedSceneRevision, retained.appliedSceneRevision);
    EXPECT_EQ(scene.GetObjects().data(), frozen.GetObjects().data());
    ASSERT_NE(scene.FindObject(42), nullptr);
    EXPECT_EQ(scene.FindObject(42)->previousWorldMatrix[3].x, 1.0F);
    EXPECT_EQ(renderer.GetGPUScenePublicationStats().committedVersion, before.committedVersion);

    SceneRendererTestAccess::SetGPUScenePublishAllocationFailure(renderer, true);
    other.worldTransform[3].x = 21;
    ASSERT_TRUE(ApplyPersistentPrimitive(renderer, database, resources.registry, 5, other).IsApplied());
    EXPECT_FALSE(scene.IsFullGPUSceneMutation());
    EXPECT_EQ(scene.GetRetainedStats().lastRebuiltObjectCount, 1U);
    auto dirty = scene.GetGPUSceneChangedObjectIds();
    std::sort(dirty.begin(), dirty.end());
    EXPECT_EQ(dirty, (std::vector<uint64>{42, 43}));
    EXPECT_EQ(scene.FindObject(42)->previousWorldMatrix[3].x, 2.0F);
    EXPECT_EQ(frozen.FindObject(42)->previousWorldMatrix[3].x, 1.0F);
    const auto failed = renderer.GetGPUScenePublicationStats();
    EXPECT_EQ(failed.failureReason, GPUScenePublicationFailureReason::AllocationFailed);
    EXPECT_EQ(failed.committedVersion, before.committedVersion);
    EXPECT_EQ(failed.committedSourceSequence, 3U);
    CheckMotionMirror(renderer, *frozen.FindObject(42));
    CheckMotionMirror(renderer, *frozen.FindObject(43));
    renderer.MarkAcceptedFramePresented();

    SceneRendererTestAccess::SetGPUScenePublishAllocationFailure(renderer, false);
    ASSERT_TRUE(ApplyPersistentStaticFrame(renderer, database, resources.registry, 6).IsApplied());
    const auto recovered = renderer.GetGPUScenePublicationStats();
    EXPECT_EQ(recovered.mutationTotals.fullPublicationCount,
              before.mutationTotals.fullPublicationCount + 1U);
    ASSERT_TRUE(recovered.complete);
    EXPECT_EQ(recovered.committedSourceSequence, 6U);
    EXPECT_EQ(scene.FindObject(43)->previousWorldMatrix[3].x, 21.0F);
    for (const auto& object : scene.GetObjects())
        CheckMotionMirror(renderer, object);
    renderer.MarkAcceptedFramePresented();
    ASSERT_TRUE(ApplyPersistentStaticFrame(renderer, database, resources.registry, 7).IsApplied());
    EXPECT_TRUE(scene.GetGPUSceneChangedObjectIds().empty());
    EXPECT_EQ(renderer.GetGPUScenePublicationStats().committedVersion, recovered.committedVersion);
    EXPECT_EQ(renderer.GetGPUScenePublicationStats().committedSourceSequence, 7U);
}

TEST(RenderSceneValidation,
     RejectedPresentResetsProductionMotionAndGPUSceneUntilRecovery)
{
    ScopedRenderSceneTestLog log;
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const auto mesh = resources.AddMeshWithMetadata(
        {920}, createInfo, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    SceneRenderer renderer;
    const auto expectMotion = [&](uint64 sequence, float current, float previous, bool valid)
    {
        const auto& scene = renderer.GetRenderScene();
        ASSERT_EQ(scene.GetObjectCount(), 1U);
        const auto& object = scene.GetObject(0);
        EXPECT_FLOAT_EQ(object.worldMatrix[3].x, current);
        EXPECT_EQ(object.previousWorldMatrixValid != 0, valid);
        EXPECT_FLOAT_EQ(object.previousWorldMatrix[3].x, previous);

        const auto& publication = renderer.GetGPUScenePublicationStats();
        ASSERT_EQ(publication.failureReason, GPUScenePublicationFailureReason::None);
        ASSERT_EQ(publication.committedSourceSequence, sequence);
        const auto& rows = SceneRendererTestAccess::GetCommittedGPUScene(renderer).transforms;
        const auto row = std::find_if(rows.begin(), rows.end(), [&](const auto& entry)
        {
            return HasGPUSceneRowFlag(entry.header.flags, GPUSceneRowFlags::Live) &&
                   UnpackGPUSceneUint64(entry.header.objectId) == object.entityId;
        });
        ASSERT_NE(row, rows.end());
        EXPECT_FLOAT_EQ(row->worldFromLocal.rows[0].w, current);
        EXPECT_EQ(HasGPUSceneTransformFlag(
                      row->transformFlags, GPUSceneTransformFlags::PreviousWorldFromLocalValid),
                  valid);
        EXPECT_FLOAT_EQ(row->previousWorldFromLocal.rows[0].w, previous);
    };
    auto first = MakeFrame(101, 1, 1, false, {MakePrimitive(mesh, {}, {1, 0, 0})});
    ASSERT_NE(first.frame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(*first.frame, first.database, resources.registry).IsApplied());
    renderer.MarkAcceptedFramePresented();
    const auto move = [&](uint64 sequence, float x)
    {
        return ApplyPersistentPrimitive(renderer, first.database, resources.registry,
                                        sequence, MakePrimitive(mesh, {}, {x, 0, 0}));
    };
    ASSERT_TRUE(move(102, 2).IsApplied());
    expectMotion(102, 2, 1, true);
    ASSERT_NE(renderer.GetRenderScene().GetView().cameraPosition.z,
              first.frame->GetView().cameraPosition.z);
    renderer.MarkAcceptedFramePresented(false);
    EXPECT_EQ(renderer.GetLastPresentedFrameSequence(), 102U);
    const auto& rejected = renderer.GetFrameDiagnostics().mutationEvidence;
    EXPECT_EQ(rejected.completion.completedPresentationCount, 2U);
    EXPECT_EQ(rejected.completion.completedFrameSequence, 102U);
    EXPECT_FALSE(rejected.presentedScene.IsValid());
    EXPECT_EQ(renderer.GetRenderScene().GetLastRenderedView().cameraPosition,
              first.frame->GetView().cameraPosition);

    const auto recovery = move(103, 3);
    ASSERT_TRUE(recovery.IsApplied());
    EXPECT_TRUE(recovery.temporalHistoryReset);
    EXPECT_EQ(renderer.GetViewData().previousViewProjectionValid, 0U);
    expectMotion(103, 3, 3, false);
    renderer.MarkAcceptedFramePresented();
    const auto& receipt = renderer.GetFrameDiagnostics().mutationEvidence.presentedScene;
    ASSERT_TRUE(receipt.IsValid());
    EXPECT_EQ(receipt.baseSceneRevision, 1U);
    EXPECT_EQ(receipt.appliedSceneRevision, 3U);
    EXPECT_EQ(receipt.mutations.primitives.upsertCount, 2U);
    ASSERT_TRUE(move(104, 4).IsApplied());
    expectMotion(104, 4, 3, true);
}

TEST(RenderSceneValidation,
     RejectedPoseOnlyPresentRequiresQualifiedRecoveryBeforeSkinningReuse)
{
    ScopedRenderSceneTestLog log;
    RegistryFixture resources;
    const auto mesh = resources.Add({921}, RenderResourceKind::Mesh, true);
    SceneRenderer renderer;
    RenderSceneDatabase database;
    const auto pose = [&](uint64 sequence, uint64 value)
    {
        return ApplyPersistentPrimitive(renderer, database, resources.registry, sequence,
                                        MakeSkinnedPrimitive(mesh, static_cast<float>(value), value));
    };
    ASSERT_TRUE(pose(101, 1).IsApplied());
    renderer.MarkAcceptedFramePresented();
    ASSERT_TRUE(ApplyPersistentStaticFrame(renderer, database, resources.registry, 102).IsApplied());
    renderer.MarkAcceptedFramePresented();
    ASSERT_TRUE(pose(103, 2).IsApplied());
    const auto& scene = renderer.GetRenderScene();
    ASSERT_EQ(scene.GetPendingPresentedSceneReceipt().realizationMode,
              RenderSceneRealizationMode::Incremental);
    const auto recording = scene.CaptureDrawObjects();
    ASSERT_TRUE(recording.GetObject(0).HasValidPreviousSkinningPalette());
    ASSERT_EQ(recording.GetObject(0).previousSkinningPalette.poseSequence, 1U);
    renderer.MarkAcceptedFramePresented(false);
    EXPECT_EQ(recording.GetObject(0).previousSkinningPalette.poseSequence, 1U);
    EXPECT_EQ(scene.GetObject(0).previousSkinningPalette.poseSequence, 1U);
    ASSERT_NE(RenderSceneTestAccess::FindSkinningHistory(scene, 42), nullptr);
    EXPECT_EQ(RenderSceneTestAccess::FindSkinningHistory(scene, 42)->poseSequence, 1U);

    // The pose itself remains in the database. Even a second recovery attempt
    // must not sample it until a qualified presentation has actually used it.
    for (uint64 sequence : {104U, 105U})
    {
        const auto retry = ApplyPersistentStaticFrame(renderer, database, resources.registry, sequence);
        ASSERT_TRUE(retry.IsApplied());
        EXPECT_TRUE(retry.temporalHistoryReset);
        const auto& object = scene.GetObject(0);
        EXPECT_EQ(object.skinningPalette.poseSequence, 2U);
        EXPECT_FALSE(object.HasValidPreviousSkinningPalette());
        EXPECT_TRUE(object.previousSkinningMatrices.empty());
        EXPECT_EQ(object.previousWorldMatrixValid, 0U);
        ASSERT_NE(RenderSceneTestAccess::FindSkinningHistory(scene, 42), nullptr);
        EXPECT_EQ(RenderSceneTestAccess::FindSkinningHistory(scene, 42)->poseSequence, 1U);
        if (sequence == 104U)
            renderer.DiscardUnpresentedFrame();
    }
    renderer.MarkAcceptedFramePresented();
    ASSERT_TRUE(pose(106, 3).IsApplied());
    const auto& next = scene.GetObject(0);
    ASSERT_TRUE(next.HasValidPreviousSkinningPalette());
    EXPECT_EQ(next.previousSkinningPalette.poseSequence, 2U);
    EXPECT_FLOAT_EQ(next.previousSkinningMatrices[0][3].x, 2.0f);
}

TEST(RenderSceneValidation,
     SkippedPoseUpdateCommitsOnStaticReuseOrUnrelatedIncrementalChange)
{
    for (const bool changeSky : {false, true})
    {
        SCOPED_TRACE(changeSky);
        RegistryFixture resources;
        const auto mesh = resources.Add({922}, RenderResourceKind::Mesh, true);
        SceneRenderer renderer;
        RenderSceneDatabase database;
        const auto pose = [&](uint64 sequence, uint64 value)
        {
            return ApplyPersistentPrimitive(renderer, database, resources.registry, sequence,
                                            MakeSkinnedPrimitive(mesh, static_cast<float>(value), value));
        };
        ASSERT_TRUE(pose(101, 1).IsApplied());
        renderer.MarkAcceptedFramePresented();
        ASSERT_TRUE(ApplyPersistentStaticFrame(renderer, database, resources.registry, 102).IsApplied());
        renderer.MarkAcceptedFramePresented();
        ASSERT_TRUE(pose(103, 2).IsApplied());
        renderer.DiscardUnpresentedFrame();
        if (changeSky)
        {
            RenderSceneMutationAccumulator update;
            update.Begin(database.GetRevision());
            RenderSkySnapshot sky;
            sky.intensity = 2.0f;
            update.UpsertSky(sky);
            ASSERT_TRUE(database.Apply(update.Build(database.GetRevision() + 1)).IsApplied());
        }
        const auto retry = ApplyPersistentStaticFrame(renderer, database, resources.registry, 104);
        ASSERT_TRUE(retry.IsApplied());
        const auto& scene = renderer.GetRenderScene();
        EXPECT_EQ(scene.GetPendingPresentedSceneReceipt().realizationMode,
                  changeSky ? RenderSceneRealizationMode::Incremental
                            : RenderSceneRealizationMode::StaticReuse);
        const auto recording = scene.CaptureDrawObjects();
        ASSERT_EQ(recording.GetObject(0).previousSkinningPalette.poseSequence, 1U);
        ASSERT_EQ(recording.GetObject(0).skinningPalette.poseSequence, 2U);
        renderer.MarkAcceptedFramePresented();
        EXPECT_EQ(recording.GetObject(0).previousSkinningPalette.poseSequence, 1U);
        EXPECT_EQ(scene.GetObject(0).previousSkinningPalette.poseSequence, 2U);
        ASSERT_TRUE(pose(105, 3).IsApplied());
        const auto& next = scene.GetObject(0);
        ASSERT_TRUE(next.HasValidPreviousSkinningPalette());
        EXPECT_EQ(next.previousSkinningPalette.poseSequence, 2U);
        EXPECT_FLOAT_EQ(next.previousSkinningMatrices[0][3].x, 2.0f);
    }
}

TEST(RenderSceneValidation,
     SkippedInsertionBecomesHistoryOnlyAfterSameRevisionPresents)
{
    RegistryFixture resources;
    const auto mesh = resources.Add({924}, RenderResourceKind::Mesh, true);
    SceneRenderer renderer;
    auto first = MakeFrame(101, 1, 1, false, {});
    ASSERT_NE(first.frame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(*first.frame, first.database, resources.registry).IsApplied());
    renderer.MarkAcceptedFramePresented();
    const auto& scene = renderer.GetRenderScene();
    ASSERT_TRUE(ApplyPersistentPrimitive(renderer, first.database, resources.registry, 102,
                                         MakeSkinnedPrimitive(mesh, 1.0f, 1)).IsApplied());
    ASSERT_NE(scene.FindObject(42), nullptr);
    renderer.DiscardUnpresentedFrame();
    EXPECT_EQ(RenderSceneTestAccess::FindObjectMotionHistory(scene, 42), nullptr);
    EXPECT_EQ(RenderSceneTestAccess::FindSkinningHistory(scene, 42), nullptr);

    ASSERT_TRUE(ApplyPersistentStaticFrame(renderer, first.database, resources.registry, 103).IsApplied());
    const auto recording = scene.CaptureDrawObjects();
    ASSERT_NE(recording.FindObject(42), nullptr);
    EXPECT_EQ(recording.FindObject(42)->previousWorldMatrixValid, 0U);
    EXPECT_FALSE(recording.FindObject(42)->HasValidPreviousSkinningPalette());
    EXPECT_EQ(RenderSceneTestAccess::FindObjectMotionHistory(scene, 42), nullptr);
    EXPECT_EQ(RenderSceneTestAccess::FindSkinningHistory(scene, 42), nullptr);
    renderer.MarkAcceptedFramePresented();
    EXPECT_NE(RenderSceneTestAccess::FindObjectMotionHistory(scene, 42), nullptr);
    ASSERT_NE(RenderSceneTestAccess::FindSkinningHistory(scene, 42), nullptr);
    EXPECT_EQ(RenderSceneTestAccess::FindSkinningHistory(scene, 42)->poseSequence, 1U);
    EXPECT_FALSE(recording.FindObject(42)->HasValidPreviousSkinningPalette());
    const auto& receipt = renderer.GetFrameDiagnostics().mutationEvidence.presentedScene;
    ASSERT_TRUE(receipt.IsValid());
    EXPECT_EQ(receipt.baseSceneRevision, 1U);
    EXPECT_EQ(receipt.appliedSceneRevision, 2U);
    EXPECT_EQ(receipt.mutations.primitives.upsertCount, 1U);

    ASSERT_TRUE(ApplyPersistentPrimitive(renderer, first.database, resources.registry, 104,
                                         MakeSkinnedPrimitive(mesh, 2.0f, 2)).IsApplied());
    const auto* next = scene.FindObject(42);
    ASSERT_NE(next, nullptr);
    EXPECT_EQ(next->previousWorldMatrixValid, 1U);
    ASSERT_TRUE(next->HasValidPreviousSkinningPalette());
    EXPECT_EQ(next->previousSkinningPalette.poseSequence, 1U);
    EXPECT_FLOAT_EQ(next->previousSkinningMatrices[0][3].x, 1.0f);
}

TEST(RenderSceneValidation,
     SkippedRemovalRetiresHistoryOnlyWhenStaticReusePresents)
{
    RegistryFixture resources;
    const auto mesh = resources.Add({923}, RenderResourceKind::Mesh, true);
    SceneRenderer renderer;
    RenderSceneDatabase database;
    ASSERT_TRUE(ApplyPersistentPrimitive(renderer, database, resources.registry, 101,
                                         MakeSkinnedPrimitive(mesh, 1.0f, 1)).IsApplied());
    renderer.MarkAcceptedFramePresented();
    ASSERT_TRUE(ApplyPersistentStaticFrame(renderer, database, resources.registry, 102).IsApplied());
    renderer.MarkAcceptedFramePresented();
    const auto& scene = renderer.GetRenderScene();
    const auto prior = scene.CaptureDrawObjects();
    ASSERT_NE(RenderSceneTestAccess::FindObjectMotionHistory(scene, 42), nullptr);
    ASSERT_NE(RenderSceneTestAccess::FindSkinningHistory(scene, 42), nullptr);
    EXPECT_EQ(RenderSceneTestAccess::FindObjectMotionHistory(prior, 42), nullptr);
    EXPECT_EQ(RenderSceneTestAccess::FindSkinningHistory(prior, 42), nullptr);
    ASSERT_TRUE(ApplyPersistentRemoval(renderer, database, resources.registry, 103, 42).IsApplied());
    renderer.DiscardUnpresentedFrame();
    EXPECT_EQ(scene.FindObject(42), nullptr);
    EXPECT_NE(RenderSceneTestAccess::FindObjectMotionHistory(scene, 42), nullptr);
    EXPECT_NE(RenderSceneTestAccess::FindSkinningHistory(scene, 42), nullptr);
    const auto retry = ApplyPersistentStaticFrame(renderer, database, resources.registry, 104);
    ASSERT_TRUE(retry.IsApplied());
    EXPECT_FALSE(retry.sceneMutated);
    EXPECT_NE(RenderSceneTestAccess::FindObjectMotionHistory(scene, 42), nullptr);
    EXPECT_NE(RenderSceneTestAccess::FindSkinningHistory(scene, 42), nullptr);
    renderer.MarkAcceptedFramePresented();
    EXPECT_EQ(RenderSceneTestAccess::FindObjectMotionHistory(scene, 42), nullptr);
    EXPECT_EQ(RenderSceneTestAccess::FindSkinningHistory(scene, 42), nullptr);
    ASSERT_NE(prior.FindObject(42), nullptr);
    EXPECT_EQ(prior.FindObject(42)->skinningPalette.poseSequence, 1U);
    const auto& receipt = renderer.GetFrameDiagnostics().mutationEvidence.presentedScene;
    ASSERT_TRUE(receipt.IsValid());
    EXPECT_EQ(receipt.realizationMode, RenderSceneRealizationMode::StaticReuse);
    EXPECT_EQ(receipt.baseSceneRevision, 1U);
    EXPECT_EQ(receipt.appliedSceneRevision, 2U);
    EXPECT_EQ(receipt.mutations.primitives.removeCount, 1U);
}

TEST(RenderSceneValidation,
     SkinningPaletteHistoryUsesOnlyLastSuccessfullyPresentedPalette)
{
    RegistryFixture resources;
    const RenderResourceHandle mesh =
        resources.Add({905}, RenderResourceKind::Mesh, true);
    RenderScene scene;
    RenderSceneDatabase database;

    ASSERT_TRUE(ApplyPersistentPrimitive(
                    scene,
                    database,
                    resources.registry,
                    701,
                    MakeSkinnedPrimitive(mesh, 1.0f, 1))
                    .IsApplied());
    const RenderObject& first = scene.GetObject(0);
    EXPECT_FALSE(first.HasValidPreviousSkinningPalette());

    scene.MarkAcceptedFrameRendered();
    // Complete the pre-existing world-transform settle publication before
    // exercising incremental pose changes.
    ASSERT_TRUE(ApplyPersistentStaticFrame(
                    scene, database, resources.registry, 702)
                    .IsApplied());
    scene.MarkAcceptedFrameRendered();

    ASSERT_TRUE(ApplyPersistentPrimitive(
                    scene,
                    database,
                    resources.registry,
                    703,
                    MakeSkinnedPrimitive(mesh, 2.0f, 2))
                    .IsApplied());
    const RenderObject& second = scene.GetObject(0);
    ASSERT_TRUE(second.HasValidPreviousSkinningPalette());
    EXPECT_EQ(second.previousSkinningPalette.poseSequence, 1U);
    ASSERT_EQ(second.previousSkinningMatrices.size(), 2U);
    EXPECT_FLOAT_EQ(second.previousSkinningMatrices[0][3].x, 1.0f);

    // Applying a newer pose without presentation must continue to reference
    // the first actual presentation, not the previous ApplyFrame call.
    ASSERT_TRUE(ApplyPersistentPrimitive(
                    scene,
                    database,
                    resources.registry,
                    704,
                    MakeSkinnedPrimitive(mesh, 3.0f, 3))
                    .IsApplied());
    const RenderObject& third = scene.GetObject(0);
    ASSERT_TRUE(third.HasValidPreviousSkinningPalette());
    EXPECT_EQ(third.previousSkinningPalette.poseSequence, 1U);
    EXPECT_FLOAT_EQ(third.previousSkinningMatrices[0][3].x, 1.0f);

    // A rejected packet must not advance the pending palette either.
    const std::unique_ptr<const RenderFramePacketV5> rejected =
        MakeFramePacketV5(705, database.GetRevision() + 1U);
    ASSERT_NE(rejected, nullptr);
    EXPECT_EQ(scene.ApplyFrameV5(*rejected, database, resources.registry).code,
              RenderFrameApplyCode::InvalidPacket);

    ASSERT_TRUE(ApplyPersistentPrimitive(
                    scene,
                    database,
                    resources.registry,
                    706,
                    MakeSkinnedPrimitive(mesh, 4.0f, 4))
                    .IsApplied());
    const RenderObject& retry = scene.GetObject(0);
    ASSERT_TRUE(retry.HasValidPreviousSkinningPalette());
    EXPECT_EQ(retry.previousSkinningPalette.poseSequence, 1U);
    EXPECT_FLOAT_EQ(retry.previousSkinningMatrices[0][3].x, 1.0f);

    const auto recording = scene.CaptureDrawObjects();
    EXPECT_EQ(recording.GetObjects().data(), scene.GetObjects().data());
    scene.MarkAcceptedFrameRendered();
    EXPECT_NE(recording.GetObjects().data(), scene.GetObjects().data());
    EXPECT_EQ(recording.GetObject(0).previousSkinningPalette.poseSequence, 1U);
    EXPECT_FLOAT_EQ(recording.GetObject(0).previousSkinningMatrices[0][3].x, 1.0f);
    const RenderObject& settledAfterPresent = scene.GetObject(0);
    ASSERT_TRUE(settledAfterPresent.HasValidPreviousSkinningPalette());
    EXPECT_EQ(settledAfterPresent.previousSkinningPalette.poseSequence, 4U);
    EXPECT_FLOAT_EQ(
        settledAfterPresent.previousSkinningMatrices[0][3].x, 4.0f);

    // No scene delta means the retained object itself is reused. Its previous
    // palette must already be the just-presented pose or velocity would repeat
    // the prior P4-P1 deformation indefinitely.
    ASSERT_TRUE(ApplyPersistentStaticFrame(
                    scene, database, resources.registry, 707)
                    .IsApplied());
    const RenderObject& retainedStatic = scene.GetObject(0);
    ASSERT_TRUE(retainedStatic.HasValidPreviousSkinningPalette());
    EXPECT_EQ(retainedStatic.previousSkinningPalette.poseSequence, 4U);
    EXPECT_FLOAT_EQ(retainedStatic.previousSkinningMatrices[0][3].x, 4.0f);
    scene.MarkAcceptedFrameRendered();

    ASSERT_TRUE(ApplyPersistentPrimitive(
                    scene,
                    database,
                    resources.registry,
                    708,
                    MakeSkinnedPrimitive(mesh, 5.0f, 5))
                    .IsApplied());
    const RenderObject& afterPresent = scene.GetObject(0);
    ASSERT_TRUE(afterPresent.HasValidPreviousSkinningPalette());
    EXPECT_EQ(afterPresent.previousSkinningPalette.poseSequence, 4U);
    EXPECT_FLOAT_EQ(afterPresent.previousSkinningMatrices[0][3].x, 4.0f);
}

TEST(RenderSceneValidation,
     SkinningPaletteHistoryRejectsIncompatibleProviderModelAndCount)
{
    RegistryFixture resources;
    const RenderResourceHandle mesh =
        resources.Add({906}, RenderResourceKind::Mesh, true);
    RenderScene scene;
    RenderSceneDatabase database;
    constexpr uint64 provider = 0x0000000B00000001ULL;
    constexpr uint64 model = 1002;

    ASSERT_TRUE(ApplyPersistentPrimitive(
                    scene,
                    database,
                    resources.registry,
                    801,
                    MakeSkinnedPrimitive(mesh, 1.0f, 1, provider, model))
                    .IsApplied());
    scene.MarkAcceptedFrameRendered();
    ASSERT_TRUE(ApplyPersistentStaticFrame(
                    scene, database, resources.registry, 802)
                    .IsApplied());
    scene.MarkAcceptedFrameRendered();

    ASSERT_TRUE(ApplyPersistentPrimitive(
                    scene,
                    database,
                    resources.registry,
                    803,
                    MakeSkinnedPrimitive(mesh, 2.0f, 2, provider + 1U, model))
                    .IsApplied());
    EXPECT_FALSE(scene.GetObject(0).HasValidPreviousSkinningPalette());

    ASSERT_TRUE(ApplyPersistentPrimitive(
                    scene,
                    database,
                    resources.registry,
                    804,
                    MakeSkinnedPrimitive(mesh, 3.0f, 3, provider, model + 1U))
                    .IsApplied());
    EXPECT_FALSE(scene.GetObject(0).HasValidPreviousSkinningPalette());

    ASSERT_TRUE(ApplyPersistentPrimitive(
                    scene,
                    database,
                    resources.registry,
                    805,
                    MakeSkinnedPrimitive(mesh, 4.0f, 4, provider, model, 1))
                    .IsApplied());
    EXPECT_FALSE(scene.GetObject(0).HasValidPreviousSkinningPalette());
}

TEST(RenderSceneValidation,
     SkinningPaletteHistoryInvalidatesForRemovalFullResetAndClear)
{
    RegistryFixture resources;
    const RenderResourceHandle mesh =
        resources.Add({907}, RenderResourceKind::Mesh, true);
    constexpr uint64 provider = 0x0000000C00000001ULL;
    constexpr uint64 model = 1003;

    RenderScene scene;
    RenderSceneDatabase database;
    ASSERT_TRUE(ApplyPersistentPrimitive(
                    scene,
                    database,
                    resources.registry,
                    901,
                    MakeSkinnedPrimitive(mesh, 1.0f, 1, provider, model))
                    .IsApplied());
    scene.MarkAcceptedFrameRendered();
    ASSERT_TRUE(ApplyPersistentStaticFrame(
                    scene, database, resources.registry, 902)
                    .IsApplied());
    scene.MarkAcceptedFrameRendered();

    ASSERT_TRUE(ApplyPersistentRemoval(
                    scene, database, resources.registry, 903, 42)
                    .IsApplied());
    EXPECT_EQ(scene.GetObjectCount(), 0U);
    RenderPrimitiveSnapshot rebound =
        MakeSkinnedPrimitive(mesh, 2.0f, 2, provider, model);
    rebound.objectId = 43;
    rebound.source.entitySlot = 43;
    ASSERT_TRUE(ApplyPersistentPrimitive(
                    scene,
                    database,
                    resources.registry,
                    904,
                    std::move(rebound))
                    .IsApplied());
    EXPECT_FALSE(scene.GetObject(0).HasValidPreviousSkinningPalette());

    scene.MarkAcceptedFrameRendered();
    RenderPrimitiveSnapshot afterFullReset =
        MakeSkinnedPrimitive(mesh, 3.0f, 3, provider, model);
    afterFullReset.objectId = 43;
    afterFullReset.source.entitySlot = 43;
    ASSERT_TRUE(ApplyPersistentPrimitive(
                    scene,
                    database,
                    resources.registry,
                    905,
                    std::move(afterFullReset),
                    true)
                    .IsApplied());
    EXPECT_TRUE(scene.IsTemporalHistoryReset());
    EXPECT_FALSE(scene.GetObject(0).HasValidPreviousSkinningPalette());

    scene.Clear();
    RenderPrimitiveSnapshot afterClear =
        MakeSkinnedPrimitive(mesh, 4.0f, 4, provider, model);
    afterClear.objectId = 45;
    afterClear.source.entitySlot = 45;
    ASSERT_TRUE(ApplyPersistentPrimitive(
                    scene,
                    database,
                    resources.registry,
                    906,
                    std::move(afterClear),
                    true)
                    .IsApplied());
    EXPECT_FALSE(scene.GetObject(0).HasValidPreviousSkinningPalette());

}

TEST(RenderSceneValidation,
     MutationEvidenceEpochAdvancesWhenFullUploadCountDrops)
{
    SceneRenderer renderer;
    RenderMutationEvidenceDiagnostics previous{};
    previous.gpuSceneUpload.fullUploadCount = 1;

    EXPECT_EQ(2U,
              SceneRendererTestAccess::ObserveMutationEvidenceAfter(
                  renderer, previous));
}

TEST(RenderSceneValidation,
     MutationEvidenceEpochAdvancesWhenSubmittedUploadedRowsDrop)
{
    SceneRenderer renderer;
    RenderMutationEvidenceDiagnostics previous{};
    previous.gpuSceneUpload.submittedUploadedRowCount[
        static_cast<uint32>(GPUSceneDiagnosticsTable::Draws)] = 1;

    EXPECT_EQ(2U,
              SceneRendererTestAccess::ObserveMutationEvidenceAfter(
                  renderer, previous));
}

TEST(RenderSceneValidation, GPUScenePublicationFailureCannotRejectAnAppliedFrame)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {700}, createInfo, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    SceneRenderer renderer;

    V5FrameInput first = MakeFrame(
        101, 1, 1, false, {MakePrimitive(mesh)});
    ASSERT_NE(first.frame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *first.frame, first.database, resources.registry).IsApplied());
    renderer.GetRenderScene().MarkAcceptedFrameRendered();
    const GPUScenePublicationStats before =
        renderer.GetGPUScenePublicationStats();
    ASSERT_EQ(before.failureReason, GPUScenePublicationFailureReason::None);
    ASSERT_EQ(before.publishedObjectCount, 1U);

    SceneRendererTestAccess::SetGPUScenePublishAllocationFailure(renderer, true);
    V5FrameInput second = MakeFrame(
        102, 2, 1, false, {MakePrimitive(mesh)});
    second.frame = MakeFramePacketV5(102, 2, 1, 1, false);
    ASSERT_NE(second.frame, nullptr);
    const RenderFrameApplyResult applied =
        renderer.ApplyFrameV5(
            *second.frame, second.database, resources.registry);

    EXPECT_TRUE(applied.IsApplied());
    EXPECT_EQ(renderer.GetRenderScene().GetAcceptedHeader().sequence, 102U);
    const GPUScenePublicationStats& failed =
        renderer.GetGPUScenePublicationStats();
    EXPECT_EQ(failed.failureReason, GPUScenePublicationFailureReason::AllocationFailed);
    EXPECT_EQ(failed.committedVersion, before.committedVersion);
    EXPECT_EQ(failed.committedSourceSequence, before.committedSourceSequence);
    EXPECT_EQ(failed.publishedObjectCount, before.publishedObjectCount);
    EXPECT_EQ(failed.publishedDrawCount, before.publishedDrawCount);
    EXPECT_FALSE(failed.executionEligible);

    const GPUSceneDiagnostics snapshot = renderer.GetGPUSceneDiagnostics();
    EXPECT_TRUE(snapshot.available);
    EXPECT_TRUE(snapshot.informationalOnly);
    EXPECT_TRUE(snapshot.publicationAttempted);
    EXPECT_TRUE(snapshot.publicationFailed);
    EXPECT_FALSE(snapshot.publicationPublished);
    EXPECT_FALSE(snapshot.publicationComplete);
    EXPECT_EQ(snapshot.publicationFailureReason,
              GPUScenePublicationFailureReason::AllocationFailed);
    EXPECT_EQ(snapshot.committedVersion, before.committedVersion);
    const GPUSceneDiagnostics copied = snapshot;
    EXPECT_EQ(copied.committedVersion, snapshot.committedVersion);
    EXPECT_EQ(copied.publicationPublished, snapshot.publicationPublished);

    // The direct path may render the accepted scene even though publication
    // failed. A later static frame must therefore retry from the complete
    // retained scene instead of waiting indefinitely for another mutation.
    renderer.GetRenderScene().MarkAcceptedFrameRendered();
    SceneRendererTestAccess::SetGPUScenePublishAllocationFailure(renderer, false);
    const std::unique_ptr<const RenderFramePacketV5> retryFrame =
        MakeFramePacketV5(103, 2, 1, 1, false);
    const RenderFrameApplyResult retried = renderer.ApplyFrameV5(
        *retryFrame, second.database, resources.registry);
    ASSERT_TRUE(retried.IsApplied());
    EXPECT_FALSE(retried.sceneMutated);
    const GPUScenePublicationStats& recovered =
        renderer.GetGPUScenePublicationStats();
    EXPECT_EQ(recovered.failureReason,
              GPUScenePublicationFailureReason::None);
    EXPECT_TRUE(recovered.complete);
    EXPECT_EQ(recovered.committedSourceSequence, 103U);
    EXPECT_EQ(recovered.publishedObjectCount, 1U);
}

TEST(RenderSceneValidation,
     StaticFrameAdvancesGPUSceneIdentityWithoutVersionOrObjectMutation)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {702}, createInfo, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    SceneRenderer renderer;

    V5FrameInput initial = MakeFrame(201, 1, 1, false, {MakePrimitive(mesh)});
    ASSERT_NE(initial.frame, nullptr);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *initial.frame, initial.database, resources.registry).IsApplied());
    renderer.GetRenderScene().MarkAcceptedFrameRendered();

    const std::unique_ptr<const RenderFramePacketV5> settleFrame =
        MakeFramePacketV5(202, 1, 1, 1, false);
    ASSERT_TRUE(renderer.ApplyFrameV5(
        *settleFrame, initial.database, resources.registry).IsApplied());
    renderer.GetRenderScene().MarkAcceptedFrameRendered();
    const GPUScenePublicationStats beforeStatic =
        renderer.GetGPUScenePublicationStats();
    ASSERT_TRUE(beforeStatic.complete);
    ASSERT_NE(beforeStatic.committedVersion, 0U);

    const std::unique_ptr<const RenderFramePacketV5> staticFrame =
        MakeFramePacketV5(203, 1, 1, 1, false);
    const RenderFrameApplyResult staticApplied = renderer.ApplyFrameV5(
        *staticFrame, initial.database, resources.registry);
    ASSERT_TRUE(staticApplied.IsApplied());
    EXPECT_FALSE(staticApplied.sceneMutated);

    const GPUScenePublicationStats& afterStatic =
        renderer.GetGPUScenePublicationStats();
    EXPECT_EQ(afterStatic.committedVersion,
              beforeStatic.committedVersion);
    EXPECT_EQ(afterStatic.committedSourceSequence, 203U);
    EXPECT_EQ(afterStatic.addCount, 0U);
    EXPECT_EQ(afterStatic.updateCount, 0U);
    EXPECT_EQ(afterStatic.removeCount, 0U);
    EXPECT_TRUE(afterStatic.complete);
}

TEST(RenderSceneValidation, GPUSceneTier2DiagnosticVersionsAreValueOnlyAndResetWithFramePlan)
{
    SceneRenderer renderer;
    SceneRendererTestAccess::SetGPUSceneTier2DiagnosticVersions(
        renderer, 47u, 47u);

    const RenderPolicyDiagnostics copied =
        renderer.GetRenderPolicyDiagnostics();
    EXPECT_EQ(copied.gpuSceneResidentVersion, 47u);
    EXPECT_EQ(copied.gpuSceneLeaseVersion, 47u);

    SceneRendererTestAccess::InvalidateRenderFramePlan(renderer);
    const RenderPolicyDiagnostics& reset = renderer.GetRenderPolicyDiagnostics();
    EXPECT_EQ(reset.gpuSceneResidentVersion, 0u);
    EXPECT_EQ(reset.gpuSceneLeaseVersion, 0u);
}

TEST(RenderSceneValidation,
     FrameExecutionStatusCompletesWithMixedCompletedAndNotAttemptedPasses)
{
    SceneRenderer renderer;
    RenderPassExecutionReport completed;
    completed.pass = RenderPassKind::Opaque;
    completed.status = RenderExecutionStatus::Completed;
    RenderPassExecutionReport omitted;
    omitted.pass = RenderPassKind::Depth;
    omitted.status = RenderExecutionStatus::NotAttempted;

    SceneRendererTestAccess::SetExecutionReport(
        renderer, {completed, omitted});
    SceneRendererTestAccess::FinalizeExecutionReport(renderer, true);

    const RenderPolicyDiagnostics& diagnostics =
        renderer.GetRenderPolicyDiagnostics();
    EXPECT_TRUE(diagnostics.reportAvailable);
    EXPECT_EQ(diagnostics.executionReport.status,
              RenderExecutionStatus::Completed);
    ASSERT_EQ(diagnostics.executionReport.passes.size(), 2U);
    EXPECT_EQ(diagnostics.executionReport.passes[0].status,
              RenderExecutionStatus::Completed);
    EXPECT_EQ(diagnostics.executionReport.passes[1].status,
              RenderExecutionStatus::NotAttempted);
}

TEST(RenderSceneValidation,
     FrameExecutionStatusFailsAtomicallyWhenAnyRecordedPassFails)
{
    SceneRenderer renderer;
    RenderPassExecutionReport completed;
    completed.pass = RenderPassKind::Depth;
    completed.status = RenderExecutionStatus::Completed;
    RenderPassExecutionReport failed;
    failed.pass = RenderPassKind::Opaque;
    failed.status = RenderExecutionStatus::Failed;

    SceneRendererTestAccess::SetExecutionReport(renderer, {completed, failed});
    SceneRendererTestAccess::FinalizeExecutionReport(renderer, true);

    const RenderPolicyDiagnostics& diagnostics =
        renderer.GetRenderPolicyDiagnostics();
    EXPECT_TRUE(diagnostics.reportAvailable);
    EXPECT_EQ(RenderExecutionStatus::Failed,
              diagnostics.executionReport.status);
    SceneRendererTestAccess::SetSubmissionReadyDiagnostics(renderer);
    EXPECT_TRUE(SceneRendererTestAccess::HasSubmissionFailure(renderer));
    ASSERT_EQ(2U, diagnostics.executionReport.passes.size());
    EXPECT_EQ(RenderExecutionStatus::Completed,
              diagnostics.executionReport.passes[0].status);
    EXPECT_EQ(RenderExecutionStatus::Failed,
              diagnostics.executionReport.passes[1].status);
}

TEST(RenderSceneValidation,
     FrameExecutionStatusStaysNotAttemptedWhenNoPassRecords)
{
    SceneRenderer renderer;
    RenderPassExecutionReport depth;
    depth.pass = RenderPassKind::Depth;
    RenderPassExecutionReport opaque;
    opaque.pass = RenderPassKind::Opaque;

    SceneRendererTestAccess::SetExecutionReport(renderer, {depth, opaque});
    SceneRendererTestAccess::FinalizeExecutionReport(renderer, true);

    const RenderPolicyDiagnostics& diagnostics =
        renderer.GetRenderPolicyDiagnostics();
    EXPECT_TRUE(diagnostics.reportAvailable);
    EXPECT_EQ(diagnostics.executionReport.status,
              RenderExecutionStatus::NotAttempted);
    ASSERT_EQ(diagnostics.executionReport.passes.size(), 2U);
    EXPECT_EQ(diagnostics.executionReport.passes[0].status,
              RenderExecutionStatus::NotAttempted);
    EXPECT_EQ(diagnostics.executionReport.passes[1].status,
              RenderExecutionStatus::NotAttempted);
}

TEST(RenderSceneValidation,
     FrameExecutionReportStaysUnavailableWhenTheGraphDoesNotExecute)
{
    SceneRenderer renderer;
    RenderPassExecutionReport completed;
    completed.pass = RenderPassKind::Opaque;
    completed.status = RenderExecutionStatus::Completed;

    SceneRendererTestAccess::SetExecutionReport(renderer, {completed});
    SceneRendererTestAccess::FinalizeExecutionReport(renderer, false);

    const RenderPolicyDiagnostics& diagnostics =
        renderer.GetRenderPolicyDiagnostics();
    EXPECT_FALSE(diagnostics.reportAvailable);
    EXPECT_EQ(diagnostics.executionReport.status,
              RenderExecutionStatus::NotAttempted);
    ASSERT_EQ(diagnostics.executionReport.passes.size(), 1U);
    EXPECT_EQ(diagnostics.executionReport.passes[0].status,
              RenderExecutionStatus::Completed);
}

TEST(RenderSceneValidation, ShadowPreviousTransformFollowsRenderedHistoryAndDiscontinuities)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {701}, createInfo, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    RenderScene scene;
    GPUSceneUpdate shadow;

    ASSERT_TRUE(Apply(scene,
                      resources.registry,
                      1,
                      1,
                      1,
                      false,
                      MakePrimitive(mesh, {}, {1.0F, 0.0F, 0.0F}))
                    .IsApplied());
    const GPUScenePublicationStats firstPublication =
        shadow.Publish(scene, resources.registry);
    ASSERT_EQ(firstPublication.failureReason,
              GPUScenePublicationFailureReason::None);
    ASSERT_TRUE(Apply(scene,
                      resources.registry,
                      2,
                      1,
                      1,
                      false,
                      MakePrimitive(mesh, {}, {1.0F, 0.0F, 0.0F}))
                    .IsApplied());
    const GPUScenePublicationStats noOpPublication =
        shadow.Publish(scene, resources.registry);
    EXPECT_EQ(noOpPublication.committedVersion,
              firstPublication.committedVersion);
    EXPECT_EQ(noOpPublication.committedSourceSequence, 2U);
    EXPECT_EQ(noOpPublication.noOpCount, 1U);

    ASSERT_TRUE(Apply(scene,
                      resources.registry,
                      3,
                      1,
                      1,
                      false,
                      MakePrimitive(mesh, {}, {2.0F, 0.0F, 0.0F}))
                    .IsApplied());
    ASSERT_EQ(shadow.Publish(scene, resources.registry).failureReason,
              GPUScenePublicationFailureReason::None);
    const GPUSceneTransformRow& acceptedButNotRendered =
        shadow.GetCommittedMirrorForTesting().transforms[1];
    EXPECT_FALSE(HasGPUSceneTransformFlag(
        acceptedButNotRendered.transformFlags,
        GPUSceneTransformFlags::PreviousWorldFromLocalValid));

    scene.MarkAcceptedFrameRendered();
    ASSERT_TRUE(Apply(scene,
                      resources.registry,
                      4,
                      1,
                      1,
                      false,
                      MakePrimitive(mesh, {}, {3.0F, 0.0F, 0.0F}))
                    .IsApplied());
    ASSERT_EQ(shadow.Publish(scene, resources.registry).failureReason,
              GPUScenePublicationFailureReason::None);
    const GPUSceneTransformRow& renderedHistory =
        shadow.GetCommittedMirrorForTesting().transforms[1];
    EXPECT_TRUE(HasGPUSceneTransformFlag(
        renderedHistory.transformFlags,
        GPUSceneTransformFlags::PreviousWorldFromLocalValid));
    EXPECT_FLOAT_EQ(renderedHistory.previousWorldFromLocal.rows[0].w, 2.0F);

    ASSERT_TRUE(Apply(scene,
                      resources.registry,
                      5,
                      1,
                      1,
                      true,
                      MakePrimitive(mesh, {}, {4.0F, 0.0F, 0.0F}))
                    .IsApplied());
    ASSERT_EQ(shadow.Publish(scene, resources.registry).failureReason,
              GPUScenePublicationFailureReason::None);
    const GPUSceneTransformRow& discontinuity =
        shadow.GetCommittedMirrorForTesting().transforms[1];
    EXPECT_FALSE(HasGPUSceneTransformFlag(
        discontinuity.transformFlags,
        GPUSceneTransformFlags::PreviousWorldFromLocalValid));
}

TEST(RenderSceneValidation,
     BuildsAuthoritativeBatchesFromRegistrySubmeshesAndBindings)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 6;
    createInfo.indexType = MeshUploadIndexType::UInt16;
    createInfo.boundsMin = {-1.0f, -1.0f, -1.0f};
    createInfo.boundsMax = {1.0f, 1.0f, 1.0f};
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {101}, createInfo,
        {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles},
         {3, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    const RenderResourceHandle maskedMaterial =
        resources.Add({102}, RenderResourceKind::Material, true);
    const RenderResourceHandle transparentMaterial =
        resources.Add({103}, RenderResourceKind::Material, true);

    RenderPrimitiveSnapshot primitive = MakePrimitive(mesh, maskedMaterial);
    primitive.submeshes = {
        {0, maskedMaterial, RenderMaterialMode::Masked},
        {1, transparentMaterial, RenderMaterialMode::Transparent}};
    V5FrameInput input = MakeFrame(
        1, 1, 1, false, {primitive});
    ASSERT_NE(input.frame, nullptr);

    RenderScene scene;
    ASSERT_TRUE(scene.ApplyFrameV5(
        *input.frame, input.database, resources.registry).IsApplied());
    const RenderObject& object = scene.GetObject(0);
    ASSERT_TRUE(object.meshBatchesAuthoritative);
    ASSERT_EQ(object.meshBatches.size(), 2U);
    EXPECT_EQ(object.meshBatches[0].material, maskedMaterial);
    EXPECT_EQ(object.meshBatches[1].material, transparentMaterial);
    EXPECT_EQ(object.meshBatches[0].materialMode, RenderMaterialMode::Masked);
    EXPECT_EQ(object.meshBatches[1].materialMode,
              RenderMaterialMode::Transparent);
    EXPECT_EQ(object.material, maskedMaterial);
    ASSERT_EQ(object.materialModes.size(), 2U);
    EXPECT_EQ(object.materialModes[1], RenderMaterialMode::Transparent);
    const auto& references = scene.GetReferencedResources();
    EXPECT_NE(std::find(references.begin(), references.end(), maskedMaterial),
              references.end());
    EXPECT_NE(std::find(references.begin(), references.end(), transparentMaterial),
              references.end());
}

TEST(RenderSceneValidation,
     RejectsIncompleteAuthoritativeBindingsWithoutMutatingScene)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 6;
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {111}, createInfo,
        {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles},
         {3, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    const RenderResourceHandle material =
        resources.Add({112}, RenderResourceKind::Material, true);
    RenderScene scene;
    ASSERT_TRUE(Apply(scene, resources.registry, 1, 1, 1, false,
                      MakePrimitive(mesh, material)).IsApplied());

    RenderPrimitiveSnapshot incomplete = MakePrimitive(mesh, material);
    incomplete.submeshes = {{0, material, RenderMaterialMode::Opaque}};
    V5FrameInput input = MakeFrame(
        2, 1, 1, false, {std::move(incomplete)});
    ASSERT_NE(input.frame, nullptr);
    EXPECT_EQ(scene.ApplyFrameV5(
                  *input.frame, input.database, resources.registry).code,
              RenderFrameApplyCode::InvalidPacket);
    EXPECT_EQ(scene.GetAcceptedHeader().sequence, 1U);
}

TEST(RenderSceneValidation, MissingSubmeshMaterialStillBuildsDrawableBatch)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {121}, createInfo,
        {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    RenderPrimitiveSnapshot primitive = MakePrimitive(mesh);
    primitive.submeshes = {{0, {}, RenderMaterialMode::Opaque}};
    RenderScene scene;
    const RenderFrameApplyResult result = Apply(
        scene, resources.registry, 1, 1, 1, false, std::move(primitive));
    ASSERT_TRUE(result.IsApplied());
    const RenderObject& object = scene.GetObject(0);
    EXPECT_TRUE(object.drawable);
    ASSERT_EQ(object.meshBatches.size(), 1U);
    EXPECT_FALSE(object.meshBatches[0].material.IsValid());
    EXPECT_TRUE(HasRenderBatchFlag(object.meshBatches[0].flags,
                                   RenderBatchFlags::MissingMaterial));
}

TEST(RenderSceneValidation,
     RetainsAcceptedPacketTemplatesAndRejectsInvalidPublications)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {122}, createInfo,
        {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    const RenderResourceHandle material =
        resources.Add({123}, RenderResourceKind::Material, true);
    RenderScene scene;

    RenderPrimitiveSnapshot initial = MakePrimitive(
        mesh, material, {1.0f, 0.0f, 0.0f});
    initial.skinMatrices = {Mat4Identity()};
    initial.hasSkinningPaletteProvider = true;
    initial.skinningPalette.providerComponentId = 0x0000000300000001ULL;
    initial.skinningPalette.sourceModelResourceId = 901;
    initial.skinningPalette.poseSequence = 17;
    const SkinningPaletteHash initialHash =
        ComputeSkinningPaletteHash(initial.skinMatrices);
    ASSERT_TRUE(initialHash.IsValid());
    initial.skinningPalette.paletteHash = initialHash.value;
    initial.skinningPalette.paletteCount = initialHash.matrixCount;
    ASSERT_TRUE(Apply(scene,
                      resources.registry,
                      1,
                      1,
                      1,
                      false,
                      std::move(initial))
                    .IsApplied());
    const RenderObject& acceptedSkinnedObject = scene.GetObject(0);
    EXPECT_TRUE(acceptedSkinnedObject.HasValidSkinningPalette());
    EXPECT_EQ(acceptedSkinnedObject.skinningPalette.poseSequence, 17u);
    const RenderDrawPacketCacheStats afterFirst =
        scene.GetDrawPacketCacheStats();
    ASSERT_EQ(afterFirst.entryCount, 1U);
    EXPECT_EQ(afterFirst.packetBuildCount, 1U);

    RenderPrimitiveSnapshot leading = MakePrimitive(mesh, material);
    leading.objectId = 43;
    leading.source.entitySlot = 43;
    RenderPrimitiveSnapshot retained = MakePrimitive(
        mesh, material, {7.0f, 0.0f, 0.0f});
    retained.skinMatrices = {Mat4Identity(), Mat4Identity()};
    retained.skinMatrices[1][3] = Vec4{2.0f, 0.0f, 0.0f, 1.0f};
    V5FrameInput second = MakeFrame(
        2, 1, 1, false, {std::move(leading), std::move(retained)});
    ASSERT_NE(second.frame, nullptr);
    ASSERT_TRUE(scene.ApplyFrameV5(
        *second.frame, second.database, resources.registry).IsApplied());

    const RenderDrawPacketCacheStats afterSecond =
        scene.GetDrawPacketCacheStats();
    EXPECT_EQ(afterSecond.packetBuildCount, afterFirst.packetBuildCount + 1U);
    EXPECT_EQ(afterSecond.entryCreationCount,
              afterFirst.entryCreationCount + 1U);
    EXPECT_EQ(afterSecond.hitCount, afterFirst.hitCount + 1U);

    std::vector<RenderDrawItem> opaque;
    std::vector<RenderDrawItem> masked;
    std::vector<RenderDrawItem> transparent;
    BuildMaterialDrawLists(
        scene, {1}, Vec3{0.0f}, opaque, masked, transparent);
    ASSERT_EQ(opaque.size(), 1U);
    EXPECT_EQ(opaque[0].packet,
              BuildLegacyMaterialDrawPacket(scene.GetObject(1).meshBatches[0]));
    EXPECT_EQ(opaque[0].packet.primitiveData, 1U);
    const auto& referencedResources = scene.GetReferencedResources();
    EXPECT_NE(std::find(referencedResources.begin(), referencedResources.end(),
                        opaque[0].packet.geometryKey.mesh),
              referencedResources.end());
    EXPECT_NE(std::find(referencedResources.begin(), referencedResources.end(),
                        opaque[0].packet.materialKey.material),
              referencedResources.end());
    const RenderDrawPacketCacheStats afterFirstDrawList =
        scene.GetDrawPacketCacheStats();
    EXPECT_EQ(afterFirstDrawList.packetBuildCount,
              afterSecond.packetBuildCount);
    EXPECT_EQ(afterFirstDrawList.entryCreationCount,
              afterSecond.entryCreationCount);

    BuildMaterialDrawLists(
        scene, {1}, Vec3{0.0f}, opaque, masked, transparent);
    const RenderDrawPacketCacheStats afterSecondDrawList =
        scene.GetDrawPacketCacheStats();
    EXPECT_EQ(afterSecondDrawList.packetBuildCount,
              afterSecond.packetBuildCount);
    EXPECT_EQ(afterSecondDrawList.entryCreationCount,
              afterSecond.entryCreationCount);

    const RenderResourceHandle stale{mesh.slot, mesh.generation + 1};
    EXPECT_EQ(Apply(scene,
                    resources.registry,
                    3,
                    1,
                    1,
                    false,
                    MakePrimitive(stale, material))
                  .code,
              RenderFrameApplyCode::StaleRequiredHandle);
    const RenderDrawPacketCacheStats afterRejected =
        scene.GetDrawPacketCacheStats();
    EXPECT_EQ(afterRejected.entryCount, afterSecond.entryCount);
    EXPECT_EQ(afterRejected.packetBuildCount, afterSecond.packetBuildCount);
    EXPECT_EQ(afterRejected.entryCreationCount,
              afterSecond.entryCreationCount);
}

TEST(RenderSceneValidation,
     BoneVertexSemanticsRequireRuntimePaletteForSkinnedPackets)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {124},
        createInfo,
        {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}},
        true);
    const RenderResourceHandle material =
        resources.Add({125}, RenderResourceKind::Material, true);
    RenderScene scene;

    RenderPrimitiveSnapshot unskinned = MakePrimitive(mesh, material);
    unskinned.skinMatrices.clear();
    ASSERT_TRUE(Apply(scene,
                      resources.registry,
                      1,
                      1,
                      1,
                      false,
                      std::move(unskinned))
                    .IsApplied());

    const RenderObject& unskinnedObject = scene.GetObject(0);
    ASSERT_FALSE(unskinnedObject.HasSkinningData());
    ASSERT_EQ(unskinnedObject.meshBatches.size(), 1U);
    const MeshBatch& unskinnedBatch = unskinnedObject.meshBatches[0];
    EXPECT_FALSE(HasRenderBatchFlag(unskinnedBatch.flags,
                                    RenderBatchFlags::Skinned));
    const RenderDrawPacket unskinnedLegacyPacket =
        BuildLegacyMaterialDrawPacket(unskinnedBatch);
    EXPECT_FALSE(unskinnedLegacyPacket.pipelineKey.skinned);
    EXPECT_EQ(static_cast<uint32>(unskinnedLegacyPacket.flags) &
                  static_cast<uint32>(RenderDrawFlags::Skinned),
              0U);

    std::vector<RenderDrawItem> opaque;
    std::vector<RenderDrawItem> masked;
    std::vector<RenderDrawItem> transparent;
    BuildMaterialDrawLists(
        scene, {0}, Vec3{0.0f}, opaque, masked, transparent);
    ASSERT_EQ(opaque.size(), 1U);
    EXPECT_FALSE(opaque[0].packet.pipelineKey.skinned);
    EXPECT_EQ(static_cast<uint32>(opaque[0].packet.flags) &
                  static_cast<uint32>(RenderDrawFlags::Skinned),
              0U);

    const RenderDrawPacketCacheStats unskinnedCache =
        scene.GetDrawPacketCacheStats();

    RenderPrimitiveSnapshot skinned = MakePrimitive(mesh, material);
    skinned.hasSkinningPaletteProvider = true;
    skinned.skinningPalette.providerComponentId = 0x0000000400000001ULL;
    skinned.skinningPalette.sourceModelResourceId = 902;
    skinned.skinningPalette.poseSequence = 18;
    const SkinningPaletteHash paletteHash =
        ComputeSkinningPaletteHash(skinned.skinMatrices);
    ASSERT_TRUE(paletteHash.IsValid());
    skinned.skinningPalette.paletteHash = paletteHash.value;
    skinned.skinningPalette.paletteCount = paletteHash.matrixCount;
    ASSERT_TRUE(Apply(scene,
                      resources.registry,
                      2,
                      2,
                      1,
                      false,
                      std::move(skinned))
                    .IsApplied());

    const RenderObject& skinnedObject = scene.GetObject(0);
    ASSERT_TRUE(skinnedObject.HasValidSkinningPalette());
    ASSERT_EQ(skinnedObject.meshBatches.size(), 1U);
    const MeshBatch& skinnedBatch = skinnedObject.meshBatches[0];
    EXPECT_TRUE(HasRenderBatchFlag(skinnedBatch.flags,
                                   RenderBatchFlags::Skinned));
    const RenderDrawPacket skinnedLegacyPacket =
        BuildLegacyMaterialDrawPacket(skinnedBatch);
    EXPECT_TRUE(skinnedLegacyPacket.pipelineKey.skinned);
    EXPECT_NE(static_cast<uint32>(skinnedLegacyPacket.flags) &
                  static_cast<uint32>(RenderDrawFlags::Skinned),
              0U);

    BuildMaterialDrawLists(
        scene, {0}, Vec3{0.0f}, opaque, masked, transparent);
    ASSERT_EQ(opaque.size(), 1U);
    EXPECT_TRUE(opaque[0].packet.pipelineKey.skinned);
    EXPECT_NE(static_cast<uint32>(opaque[0].packet.flags) &
                  static_cast<uint32>(RenderDrawFlags::Skinned),
              0U);

    const RenderDrawPacketCacheStats skinnedCache =
        scene.GetDrawPacketCacheStats();
    EXPECT_EQ(skinnedCache.packetBuildCount,
              unskinnedCache.packetBuildCount + 1U);
    EXPECT_EQ(skinnedCache.missCount, unskinnedCache.missCount + 1U);
    EXPECT_EQ(skinnedCache.GetInvalidationCount(
                  RenderDrawPacketCacheInvalidationReason::StaticStateChanged),
              unskinnedCache.GetInvalidationCount(
                  RenderDrawPacketCacheInvalidationReason::StaticStateChanged) +
                  1U);
}

TEST(RenderSceneValidation, RejectsSchemaOrderAndStaleHandlesWithoutMutation)
{
    RegistryFixture resources;
    const RenderResourceHandle mesh =
        resources.Add({3}, RenderResourceKind::Mesh, true);
    RenderScene scene;
    ASSERT_TRUE(Apply(scene,
                      resources.registry,
                      10,
                      1,
                      1,
                      false,
                      MakePrimitive(mesh, {}, {1, 0, 0}))
                    .IsApplied());

    V5FrameInput unsupported =
        MakeFrame(11, 1, 1, false, {MakePrimitive(mesh, {}, {2, 0, 0})});
    ASSERT_NE(unsupported.frame, nullptr);
    const_cast<RenderFrameHeaderV5&>(
        unsupported.frame->GetHeader()).schemaVersion += 1;
    EXPECT_EQ(scene.ApplyFrameV5(
                  *unsupported.frame,
                  unsupported.database,
                  resources.registry).code,
              RenderFrameApplyCode::UnsupportedSchema);
    EXPECT_EQ(Vec3(scene.GetObject(0).worldMatrix[3]), (Vec3{1, 0, 0}));

    EXPECT_EQ(Apply(scene,
                    resources.registry,
                    9,
                    1,
                    1,
                    false,
                    MakePrimitive(mesh, {}, {3, 0, 0}))
                  .code,
              RenderFrameApplyCode::OutOfOrder);
    EXPECT_EQ(Vec3(scene.GetObject(0).worldMatrix[3]), (Vec3{1, 0, 0}));

    const RenderResourceHandle stale{mesh.slot, mesh.generation + 1};
    EXPECT_EQ(Apply(scene,
                    resources.registry,
                    12,
                    1,
                    1,
                    false,
                    MakePrimitive(stale, {}, {4, 0, 0}))
                  .code,
              RenderFrameApplyCode::StaleRequiredHandle);
    EXPECT_EQ(scene.GetAcceptedHeader().sequence, 10U);
    EXPECT_EQ(Vec3(scene.GetObject(0).worldMatrix[3]), (Vec3{1, 0, 0}));
}

TEST(RenderSceneValidation, UsesReadyFallbackForPendingRequiredMesh)
{
    RegistryFixture resources;
    const RenderResourceHandle pending =
        resources.Add({4}, RenderResourceKind::Mesh, false);
    const RenderResourceHandle fallback =
        resources.Add({5}, RenderResourceKind::Mesh, true);
    RenderPrimitiveSnapshot primitive = MakePrimitive(pending);
    primitive.fallbackMesh = fallback;

    RenderScene scene;
    RenderFrameApplyResult result = Apply(
        scene, resources.registry, 1, 1, 1, false, std::move(primitive));
    ASSERT_TRUE(result.IsApplied());
    EXPECT_EQ(result.pendingFallbackCount, 1U);
    EXPECT_EQ(result.skippedDrawCount, 0U);
    EXPECT_EQ(scene.GetObject(0).mesh, fallback);
    EXPECT_TRUE(scene.GetObject(0).drawable);
}

TEST(RenderSceneValidation, LocalIrradianceTracksUploadGenerationAndIncrementalRetirement)
{
    RegistryFixture resources;
    RenderEnvironmentSnapshot environment;
    environment.irradianceTexture = resources.Add({401}, RenderResourceKind::Texture, true);
    environment.prefilteredTexture = resources.Add({402}, RenderResourceKind::Texture, true);
    environment.brdfLutTexture = resources.Add({403}, RenderResourceKind::Texture, true);
    const auto local = resources.Add({404}, RenderResourceKind::Texture, false);
    const auto wrong = resources.Add({405}, RenderResourceKind::Texture, false);
    resources.CompletePendingTexture(wrong, RHIFormat::RGBA8_UNORM);
    environment.localIrradianceTexture = local;
    RenderSceneDatabase database;
    RenderScene scene;
    const auto publish = [&]()
    {
        RenderSceneMutationAccumulator changes;
        const uint64 revision = database.GetRevision();
        changes.Begin(revision, revision == 0);
        changes.UpsertEnvironment(environment);
        return database.Apply(changes.Build(revision + 1)).IsApplied();
    };
    const auto apply = [&](uint64 sequence)
    {
        const auto frame = MakeFramePacketV5(sequence, database.GetRevision());
        const bool applied = frame &&
            scene.ApplyFrameV5(*frame, database, resources.registry).IsApplied();
        if (applied)
            scene.MarkAcceptedFrameRendered();
        return applied;
    };

    ASSERT_TRUE(publish());
    ASSERT_TRUE(apply(1));
    EXPECT_FALSE(scene.GetEnvironment().localIrradianceTexture.IsValid());
    EXPECT_TRUE(scene.GetReferencedResources().empty());
    resources.CompletePendingTexture(local, RHIFormat::RGBA16_FLOAT);
    ASSERT_TRUE(apply(2));
    EXPECT_EQ(scene.GetEnvironment().localIrradianceTexture, local);
    EXPECT_EQ(scene.GetReferencedResources().size(), 4U);
    const uint64 fullRebuilds = scene.GetRetainedStats().fullRebuildCount;
    environment.localIrradianceTexture = {};
    ASSERT_TRUE(publish());
    ASSERT_TRUE(apply(3));
    EXPECT_EQ(scene.GetRetainedStats().fullRebuildCount, fullRebuilds);
    EXPECT_EQ(scene.GetReferencedResources().size(), 3U);
    EXPECT_EQ(scene.GetEnvironment().irradianceTexture, environment.irradianceTexture);

    environment.localIrradianceTexture = local;
    ++environment.localIrradianceTexture.generation;
    ASSERT_TRUE(publish());
    ASSERT_TRUE(apply(4));
    EXPECT_TRUE(scene.GetReferencedResources().empty());
    environment.localIrradianceTexture = wrong;
    ASSERT_TRUE(publish());
    ASSERT_TRUE(apply(5));
    EXPECT_FALSE(scene.GetEnvironment().localIrradianceTexture.IsValid());
    environment.localIrradianceTexture = local;
    ASSERT_TRUE(publish());
    ASSERT_TRUE(apply(6));
    EXPECT_EQ(scene.GetEnvironment().localIrradianceTexture, local);
    EXPECT_EQ(scene.GetReferencedResources().size(), 4U);
    environment.localIrradianceTexture.generation = 0;
    EXPECT_FALSE(publish());
    environment.localIrradianceTexture = local;
    environment.brdfLutTexture = {};
    EXPECT_FALSE(publish());
}

TEST(RenderSceneValidation,
     StaticDatabasePromotesFallbackWhenWatchedResourceBecomesReady)
{
    RegistryFixture resources;
    const RenderResourceHandle pending =
        resources.Add({41}, RenderResourceKind::Mesh, false);
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const std::vector<MeshUploadSubmesh> submeshes = {
        {0, 3, 0, MeshUploadPrimitiveTopology::Triangles}};
    const RenderResourceHandle fallback = resources.AddMeshWithMetadata(
        {42}, createInfo, submeshes);
    RenderPrimitiveSnapshot primitive = MakePrimitive(pending);
    primitive.fallbackMesh = fallback;

    V5FrameInput input = MakeFrame(1, 1, 1, false, {primitive});
    RenderScene scene;
    ASSERT_TRUE(scene.ApplyFrameV5(
        *input.frame, input.database, resources.registry).IsApplied());
    ASSERT_EQ(scene.GetObject(0).mesh, fallback);
    scene.MarkAcceptedFrameRendered();
    const uint64 fullRebuildsBefore =
        scene.GetRetainedStats().fullRebuildCount;

    resources.CompletePendingMesh(pending, createInfo, submeshes);
    const std::unique_ptr<const RenderFramePacketV5> staticSceneFrame =
        MakeFramePacketV5(2, 1, 1, 1, false);
    const RenderFrameApplyResult promoted = scene.ApplyFrameV5(
        *staticSceneFrame, input.database, resources.registry);
    ASSERT_TRUE(promoted.IsApplied());
    EXPECT_TRUE(promoted.sceneMutated);
    EXPECT_EQ(scene.GetObject(0).mesh, pending);
    EXPECT_EQ(scene.GetRetainedStats().fullRebuildCount,
              fullRebuildsBefore + 1U);
}

TEST(RenderSceneValidation,
     StaticSceneRetainsPacketsAcrossExactContentOnlyTextureReplacement)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const std::vector<MeshUploadSubmesh> submeshes = {
        {0, 3, 0, MeshUploadPrimitiveTopology::Triangles}};
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {43}, createInfo, submeshes);
    const RenderResourceHandle texture = resources.Add(
        {44}, RenderResourceKind::Texture, true);
    const RenderResourceHandle material = resources.Add(
        {45}, RenderResourceKind::Material, true, {texture});
    EXPECT_EQ(resources.registry.GetExactKind(texture),
              RenderResourceKind::Texture);
    EXPECT_EQ(resources.registry.GetExactKind(
                  {texture.slot, texture.generation + 1U}),
              RenderResourceKind::Invalid);

    V5FrameInput input = MakeFrame(
        1, 1, 1, false, {MakePrimitive(mesh, material)});
    RenderScene scene;
    ASSERT_TRUE(scene.ApplyFrameV5(
        *input.frame, input.database, resources.registry).IsApplied());
    scene.MarkAcceptedFrameRendered();
    const std::unique_ptr<const RenderFramePacketV5> settleFrame =
        MakeFramePacketV5(2, 1, 1, 1, false);
    ASSERT_TRUE(scene.ApplyFrameV5(
        *settleFrame, input.database, resources.registry).IsApplied());
    scene.MarkAcceptedFrameRendered();

    const RenderSceneRetainedStats before = scene.GetRetainedStats();
    const RenderDrawPacketCacheStats cacheBefore =
        scene.GetDrawPacketCacheStats();
    const RenderObject& objectBefore = scene.GetObject(0);
    ASSERT_EQ(objectBefore.meshBatches.size(), 1U);
    const MeshBatch batchBefore = objectBefore.meshBatches[0];

    resources.ReplaceReadyResource(
        texture, RenderResourceKind::Texture, 1);
    const std::unique_ptr<const RenderFramePacketV5> staticFrame =
        MakeFramePacketV5(3, 1, 1, 1, false);
    const RenderFrameApplyResult refreshed = scene.ApplyFrameV5(
        *staticFrame, input.database, resources.registry);
    ASSERT_TRUE(refreshed.IsApplied());
    EXPECT_FALSE(refreshed.sceneMutated);
    EXPECT_EQ(scene.GetRetainedStats().fullRebuildCount,
              before.fullRebuildCount);
    EXPECT_EQ(scene.GetRetainedStats().incrementalUpdateCount,
              before.incrementalUpdateCount);
    EXPECT_EQ(scene.GetObjectCount(), 1U);
    EXPECT_EQ(scene.GetDrawCount(), 1U);
    const RenderObject& objectAfter = scene.GetObject(0);
    ASSERT_EQ(objectAfter.meshBatches.size(), 1U);
    EXPECT_EQ(objectAfter.entityId, objectBefore.entityId);
    EXPECT_EQ(objectAfter.mesh, objectBefore.mesh);
    EXPECT_EQ(objectAfter.material, objectBefore.material);
    EXPECT_EQ(objectAfter.meshBatches[0].mesh, batchBefore.mesh);
    EXPECT_EQ(objectAfter.meshBatches[0].submeshIndex,
              batchBefore.submeshIndex);
    EXPECT_EQ(objectAfter.meshBatches[0].material, batchBefore.material);
    EXPECT_EQ(objectAfter.meshBatches[0].materialMode,
              batchBefore.materialMode);
    const RenderDrawPacketCacheStats cacheAfter =
        scene.GetDrawPacketCacheStats();
    EXPECT_EQ(cacheAfter.entryCount, cacheBefore.entryCount);
    EXPECT_EQ(cacheAfter.packetBuildCount, cacheBefore.packetBuildCount);
}

TEST(RenderSceneValidation,
     StaticSceneRebuildsForMaterialOrMeshContentReplacement)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const std::vector<MeshUploadSubmesh> submeshes = {
        {0, 3, 0, MeshUploadPrimitiveTopology::Triangles}};
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {46}, createInfo, submeshes);
    const RenderResourceHandle material = resources.Add(
        {47}, RenderResourceKind::Material, true);
    V5FrameInput input = MakeFrame(
        1, 1, 1, false, {MakePrimitive(mesh, material)});
    RenderScene scene;
    ASSERT_TRUE(scene.ApplyFrameV5(
        *input.frame, input.database, resources.registry).IsApplied());
    scene.MarkAcceptedFrameRendered();
    const std::unique_ptr<const RenderFramePacketV5> settleFrame =
        MakeFramePacketV5(2, 1, 1, 1, false);
    ASSERT_TRUE(scene.ApplyFrameV5(
        *settleFrame, input.database, resources.registry).IsApplied());
    const uint64 fullBeforeMaterial =
        scene.GetRetainedStats().fullRebuildCount;

    resources.ReplaceReadyResource(
        material, RenderResourceKind::Material, 1);
    const std::unique_ptr<const RenderFramePacketV5> materialFrame =
        MakeFramePacketV5(3, 1, 1, 1, false);
    ASSERT_TRUE(scene.ApplyFrameV5(
        *materialFrame, input.database, resources.registry).IsApplied());
    EXPECT_EQ(scene.GetRetainedStats().fullRebuildCount,
              fullBeforeMaterial + 1U);

    const uint64 fullBeforeMesh = scene.GetRetainedStats().fullRebuildCount;
    resources.ReplaceReadyResource(mesh, RenderResourceKind::Mesh, 1);
    const std::unique_ptr<const RenderFramePacketV5> meshFrame =
        MakeFramePacketV5(4, 1, 1, 1, false);
    ASSERT_TRUE(scene.ApplyFrameV5(
        *meshFrame, input.database, resources.registry).IsApplied());
    EXPECT_EQ(scene.GetRetainedStats().fullRebuildCount, fullBeforeMesh + 1U);
}

TEST(RenderSceneValidation,
     StaticSceneRejectsTopologyUnsafeOrStaleTextureRefreshFromReuse)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const std::vector<MeshUploadSubmesh> submeshes = {
        {0, 3, 0, MeshUploadPrimitiveTopology::Triangles}};
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {48}, createInfo, submeshes);
    const RenderResourceHandle dependency = resources.Add(
        {49}, RenderResourceKind::Texture, true);
    const RenderResourceHandle texture = resources.Add(
        {50}, RenderResourceKind::Texture, true, {dependency});
    const RenderResourceHandle material = resources.Add(
        {51}, RenderResourceKind::Material, true, {texture});
    V5FrameInput input = MakeFrame(
        1, 1, 1, false, {MakePrimitive(mesh, material)});
    RenderScene scene;
    ASSERT_TRUE(scene.ApplyFrameV5(
        *input.frame, input.database, resources.registry).IsApplied());
    scene.MarkAcceptedFrameRendered();
    const std::unique_ptr<const RenderFramePacketV5> settleFrame =
        MakeFramePacketV5(2, 1, 1, 1, false);
    ASSERT_TRUE(scene.ApplyFrameV5(
        *settleFrame, input.database, resources.registry).IsApplied());

    const uint64 fullBeforeTopologyChange =
        scene.GetRetainedStats().fullRebuildCount;
    resources.ReplaceReadyResource(
        texture, RenderResourceKind::Texture, 1, {dependency});
    const std::unique_ptr<const RenderFramePacketV5> topologyFrame =
        MakeFramePacketV5(3, 1, 1, 1, false);
    const RenderFrameApplyResult topologyResult = scene.ApplyFrameV5(
        *topologyFrame, input.database, resources.registry);
    ASSERT_TRUE(topologyResult.IsApplied());
    EXPECT_TRUE(topologyResult.sceneMutated);
    EXPECT_EQ(scene.GetRetainedStats().fullRebuildCount,
              fullBeforeTopologyChange + 1U);

    const uint64 fullBeforeStale = scene.GetRetainedStats().fullRebuildCount;
    ASSERT_TRUE(resources.registry.Release(texture));
    EXPECT_EQ(resources.registry.GetExactKind(texture),
              RenderResourceKind::Invalid);
    const std::unique_ptr<const RenderFramePacketV5> staleFrame =
        MakeFramePacketV5(4, 1, 1, 1, false);
    const RenderFrameApplyResult staleResult = scene.ApplyFrameV5(
        *staleFrame, input.database, resources.registry);
    ASSERT_TRUE(staleResult.IsApplied());
    EXPECT_TRUE(staleResult.sceneMutated);
    EXPECT_EQ(scene.GetRetainedStats().fullRebuildCount,
              fullBeforeStale + 1U);
}

TEST(RenderSceneValidation,
     UsesFallbackMeshMetadataWithLegacyMaterialForEverySubmesh)
{
    RegistryFixture resources;
    const RenderResourceHandle pendingPreferred =
        resources.Add({44}, RenderResourceKind::Mesh, false);
    MeshUploadCreateInfo fallbackCreateInfo;
    fallbackCreateInfo.indexCount = 6;
    fallbackCreateInfo.indexType = MeshUploadIndexType::UInt16;
    const RenderResourceHandle readyFallback = resources.AddMeshWithMetadata(
        {45}, fallbackCreateInfo,
        {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles},
         {3, 3, 0, MeshUploadPrimitiveTopology::TriangleStrip}});
    const RenderResourceHandle legacyMaterial =
        resources.Add({46}, RenderResourceKind::Material, true);
    const RenderResourceHandle ignoredSecondMaterial =
        resources.Add({47}, RenderResourceKind::Material, true);

    RenderPrimitiveSnapshot primitive = MakePrimitive(
        pendingPreferred, legacyMaterial);
    primitive.fallbackMesh = readyFallback;
    primitive.flags |= static_cast<uint32>(RenderMaterialMode::Masked) << 8U;
    primitive.submeshes = {
        {0, legacyMaterial, RenderMaterialMode::Masked},
        {1, ignoredSecondMaterial, RenderMaterialMode::Transparent}};

    RenderScene scene;
    const RenderFrameApplyResult result = Apply(
        scene, resources.registry, 1, 1, 1, false, std::move(primitive));
    ASSERT_TRUE(result.IsApplied());
    EXPECT_EQ(result.pendingFallbackCount, 1U);
    const RenderObject& object = scene.GetObject(0);
    EXPECT_EQ(object.mesh, readyFallback);
    ASSERT_TRUE(object.meshBatchesAuthoritative);
    ASSERT_EQ(object.meshBatches.size(), 2U);
    for (const MeshBatch& batch : object.meshBatches)
    {
        EXPECT_EQ(batch.material, legacyMaterial);
        EXPECT_EQ(batch.materialMode, RenderMaterialMode::Masked);
    }
    ASSERT_EQ(object.materialModes.size(), 2U);
    EXPECT_EQ(object.material, legacyMaterial);
    EXPECT_EQ(object.materialModes[0], RenderMaterialMode::Masked);
    EXPECT_EQ(object.materialModes[1], RenderMaterialMode::Masked);
}

TEST(RenderSceneValidation,
     SynthesizesSingleSubmeshFromCreateInfoForGeometryAndDrawArguments)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 9;
    createInfo.indexType = MeshUploadIndexType::UInt16;
    createInfo.topology = MeshUploadPrimitiveTopology::TriangleStrip;
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {48}, createInfo, {});
    const RenderResourceHandle material =
        resources.Add({49}, RenderResourceKind::Material, true);

    RenderScene scene;
    ASSERT_TRUE(Apply(scene, resources.registry, 1, 1, 1, false,
                      MakePrimitive(mesh, material)).IsApplied());
    const RenderObject& object = scene.GetObject(0);
    ASSERT_TRUE(object.meshBatchesAuthoritative);
    ASSERT_EQ(object.meshBatches.size(), 1U);
    const MeshBatch& batch = object.meshBatches[0];
    EXPECT_EQ(batch.submeshIndex, 0U);
    EXPECT_EQ(batch.indexType, MeshUploadIndexType::UInt16);
    EXPECT_EQ(batch.geometry.indexOffset, 0U);
    EXPECT_EQ(batch.geometry.indexCount, 9U);
    EXPECT_EQ(batch.geometry.baseVertex, 0);
    EXPECT_EQ(batch.geometry.topology, MeshUploadPrimitiveTopology::TriangleStrip);

    const RenderDrawPacket packet = BuildLegacyMaterialDrawPacket(batch);
    EXPECT_EQ(packet.arguments.indexCount, 9U);
    EXPECT_EQ(packet.arguments.firstIndex, 0U);
    EXPECT_EQ(packet.arguments.vertexOffset, 0);
    EXPECT_EQ(packet.arguments.instanceCount, 1U);
    EXPECT_EQ(packet.arguments.firstInstance, 0U);
}

TEST(RenderSceneValidation, AcceptsQueuedRequiredMeshBeforeRegistryCreation)
{
    RegistryFixture resources;
    const RenderResourceHandle queued =
        resources.AddQueuedWithoutRegistry({41}, RenderResourceKind::Mesh);

    RenderScene scene;
    const RenderFrameApplyResult result = Apply(
        scene, resources.registry, 1, 1, 1, false, MakePrimitive(queued));

    ASSERT_TRUE(result.IsApplied());
    EXPECT_EQ(result.skippedDrawCount, 1U);
    EXPECT_FALSE(scene.GetObject(0).mesh.IsValid());
    EXPECT_FALSE(scene.GetObject(0).drawable);
}

TEST(RenderSceneValidation, MeshIdentityChangeRejectsHistoryWithoutAdvancingAbandonedFrames)
{
    RegistryFixture resources;
    const auto a = resources.Add({9101}, RenderResourceKind::Mesh, true);
    const auto b = resources.Add({9102}, RenderResourceKind::Mesh, true);
    RenderScene scene;
    ASSERT_TRUE(Apply(scene, resources.registry, 1, 1, 1, false,
                      MakePrimitive(a, {}, {1, 0, 0})).IsApplied());
    scene.MarkAcceptedFrameRendered();
    ASSERT_TRUE(Apply(scene, resources.registry, 2, 1, 1, false,
                      MakePrimitive(b, {}, {2, 0, 0})).IsApplied());
    EXPECT_EQ(scene.GetObject(0).previousWorldMatrixValid, 0u);
    EXPECT_EQ(Vec3(scene.GetObject(0).previousWorldMatrix[3]), (Vec3{2, 0, 0}));
    ASSERT_TRUE(Apply(scene, resources.registry, 3, 1, 1, false,
                      MakePrimitive(a, {}, {3, 0, 0})).IsApplied());
    EXPECT_EQ(scene.GetObject(0).previousWorldMatrixValid, 1u);
    EXPECT_EQ(Vec3(scene.GetObject(0).previousWorldMatrix[3]), (Vec3{1, 0, 0}));
    ASSERT_TRUE(Apply(scene, resources.registry, 4, 1, 1, false,
                      MakePrimitive(b, {}, {4, 0, 0})).IsApplied());
    scene.MarkAcceptedFrameRendered();
    ASSERT_TRUE(Apply(scene, resources.registry, 5, 1, 1, false,
                      MakePrimitive(b, {}, {5, 0, 0})).IsApplied());
    EXPECT_EQ(scene.GetObject(0).previousWorldMatrixValid, 1u);
    EXPECT_EQ(Vec3(scene.GetObject(0).previousWorldMatrix[3]), (Vec3{4, 0, 0}));
}

TEST(RenderSceneValidation, MeshContentReplacementInvalidatesHistoryButUnrelatedChangesDoNot)
{
    RegistryFixture resources;
    const auto mesh = resources.Add({9111}, RenderResourceKind::Mesh, true);
    RenderScene scene;
    ASSERT_TRUE(Apply(scene, resources.registry, 1, 1, 1, false,
                      MakePrimitive(mesh, {}, {1, 0, 0})).IsApplied());
    const uint64 firstRevision = scene.GetObject(0).meshContentRevision;
    ASSERT_NE(firstRevision, 0u);
    scene.MarkAcceptedFrameRendered();
    static_cast<void>(resources.Add({9112}, RenderResourceKind::Texture, true));
    ASSERT_TRUE(Apply(scene, resources.registry, 2, 1, 1, false,
                      MakePrimitive(mesh, {}, {2, 0, 0})).IsApplied());
    EXPECT_EQ(scene.GetObject(0).previousWorldMatrixValid, 1u);
    EXPECT_EQ(scene.GetObject(0).meshContentRevision, firstRevision);
    resources.ReplaceReadyResource(mesh, RenderResourceKind::Mesh, 1);
    ASSERT_TRUE(Apply(scene, resources.registry, 3, 1, 1, false,
                      MakePrimitive(mesh, {}, {3, 0, 0})).IsApplied());
    EXPECT_EQ(scene.GetObject(0).mesh, mesh);
    EXPECT_NE(scene.GetObject(0).meshContentRevision, firstRevision);
    EXPECT_EQ(scene.GetObject(0).previousWorldMatrixValid, 0u);
    ASSERT_TRUE(Apply(scene, resources.registry, 4, 1, 1, false,
                      MakePrimitive(mesh, {}, {4, 0, 0})).IsApplied());
    EXPECT_EQ(scene.GetObject(0).previousWorldMatrixValid, 0u);
    scene.MarkAcceptedFrameRendered();
    ASSERT_TRUE(Apply(scene, resources.registry, 5, 1, 1, false,
                      MakePrimitive(mesh, {}, {5, 0, 0})).IsApplied());
    EXPECT_EQ(scene.GetObject(0).previousWorldMatrixValid, 1u);
    EXPECT_EQ(Vec3(scene.GetObject(0).previousWorldMatrix[3]), (Vec3{4, 0, 0}));
}

TEST(RenderSceneValidation, PreferredMeshReadinessDoesNotReuseFallbackShapeHistory)
{
    RegistryFixture resources;
    const auto preferred = resources.Add({9121}, RenderResourceKind::Mesh, false);
    const auto fallback = resources.Add({9122}, RenderResourceKind::Mesh, true);
    auto primitive = MakePrimitive(preferred, {}, {1, 0, 0});
    primitive.fallbackMesh = fallback;
    RenderScene scene;
    ASSERT_TRUE(Apply(scene, resources.registry, 1, 1, 1, false, primitive).IsApplied());
    ASSERT_EQ(scene.GetObject(0).mesh, fallback);
    scene.MarkAcceptedFrameRendered();
    MeshUploadCreateInfo info;
    info.indexCount = 3;
    resources.CompletePendingMesh(preferred, info,
        {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    ASSERT_TRUE(Apply(scene, resources.registry, 2, 1, 1, false, primitive).IsApplied());
    EXPECT_EQ(scene.GetObject(0).mesh, preferred);
    EXPECT_EQ(scene.GetObject(0).previousWorldMatrixValid, 0u);
}

TEST(RenderSceneValidation, MotionHistoryRequiresExactMeshGenerationRevisionAndDeformationMode)
{
    RenderObject object;
    object.mesh = {1, 1};
    object.meshContentRevision = 7;
    const auto history = RenderObjectMotionHistory::Capture(object);
    EXPECT_TRUE(history.IsCompatible(object));
    object.worldMatrix[3].x = 10.0f;
    EXPECT_TRUE(history.IsCompatible(object));
    ++object.mesh.generation;
    EXPECT_FALSE(history.IsCompatible(object));
    --object.mesh.generation;
    ++object.meshContentRevision;
    EXPECT_FALSE(history.IsCompatible(object));
    object.meshContentRevision = 0;
    EXPECT_FALSE(history.IsCompatible(object));
    object.meshContentRevision = 7;
    object.skinningMatrices.push_back(Mat4Identity());
    EXPECT_FALSE(history.IsCompatible(object));
}

TEST(RenderSceneValidation, RendererMotionCacheCannotRestoreAnIncompatibleMeshHistory)
{
    RegistryFixture resources;
    const auto a = resources.Add({9131}, RenderResourceKind::Mesh, true);
    const auto b = resources.Add({9132}, RenderResourceKind::Mesh, true);
    SceneRenderer renderer;
    auto first = MakeFrame(801, 1, 1, false, {MakePrimitive(a, {}, {1, 0, 0})});
    ASSERT_TRUE(renderer.ApplyFrameV5(*first.frame, first.database, resources.registry).IsApplied());
    renderer.MarkAcceptedFramePresented();
    const auto& scene = renderer.GetRenderScene();
    const auto firstRevision = scene.GetObject(0).meshContentRevision;
    ASSERT_NE(firstRevision, 0U);
    auto abandoned = MakeFrame(802, 1, 1, false, {MakePrimitive(b, {}, {2, 0, 0})});
    ASSERT_TRUE(renderer.ApplyFrameV5(*abandoned.frame, abandoned.database, resources.registry).IsApplied());
    EXPECT_EQ(scene.GetObject(0).mesh, b);
    EXPECT_EQ(scene.GetObject(0).previousWorldMatrixValid, 0u);
    EXPECT_EQ(scene.GetObject(0).previousWorldMatrix, scene.GetObject(0).worldMatrix);
    auto retry = MakeFrame(803, 1, 1, false, {MakePrimitive(a, {}, {3, 0, 0})});
    ASSERT_TRUE(renderer.ApplyFrameV5(*retry.frame, retry.database, resources.registry).IsApplied());
    const auto& restored = scene.GetObject(0);
    EXPECT_EQ(restored.mesh, a);
    EXPECT_EQ(restored.meshContentRevision, firstRevision);
    EXPECT_EQ(restored.previousWorldMatrixValid, 1u);
    EXPECT_EQ(Vec3(restored.previousWorldMatrix[3]), (Vec3{1, 0, 0}));
    const auto recorded = scene.CaptureDrawObjects();
    EXPECT_EQ(recorded.GetObjects().data(), scene.GetObjects().data());
    resources.ReplaceReadyResource(a, RenderResourceKind::Mesh, 1);
    auto replaced = MakeFrame(804, 1, 1, false, {MakePrimitive(a, {}, {4, 0, 0})});
    ASSERT_TRUE(renderer.ApplyFrameV5(*replaced.frame, replaced.database, resources.registry).IsApplied());
    EXPECT_EQ(scene.GetObject(0).mesh, a);
    EXPECT_NE(scene.GetObject(0).meshContentRevision, firstRevision);
    EXPECT_EQ(scene.GetObject(0).previousWorldMatrixValid, 0u);
    EXPECT_EQ(scene.GetObject(0).previousWorldMatrix, scene.GetObject(0).worldMatrix);
    EXPECT_EQ(recorded.GetObject(0).meshContentRevision, firstRevision);
    EXPECT_EQ(recorded.GetObject(0).previousWorldMatrixValid, 1u);
    EXPECT_FLOAT_EQ(recorded.GetObject(0).previousWorldMatrix[3].x, 1.0F);
}

TEST(RenderSceneValidation, SequenceGapPreservesRenderedTemporalHistory)
{
    RegistryFixture resources;
    const RenderResourceHandle mesh =
        resources.Add({6}, RenderResourceKind::Mesh, true);
    RenderScene scene;
    ASSERT_TRUE(Apply(scene,
                      resources.registry,
                      10,
                      1,
                      1,
                      false,
                      MakePrimitive(mesh, {}, {1, 0, 0}))
                    .IsApplied());
    scene.MarkAcceptedFrameRendered();

    RenderFrameApplyResult gap = Apply(scene,
                                       resources.registry,
                                       13,
                                       1,
                                       1,
                                       false,
                                       MakePrimitive(mesh, {}, {3, 0, 0}));
    ASSERT_TRUE(gap.IsApplied());
    EXPECT_EQ(gap.sequenceGap, 2U);
    EXPECT_FALSE(gap.temporalHistoryReset);
    EXPECT_EQ(scene.GetObject(0).previousWorldMatrixValid, 1U);
    EXPECT_EQ(Vec3(scene.GetObject(0).previousWorldMatrix[3]),
              (Vec3{1, 0, 0}));
}

TEST(RenderSceneValidation, ResetsHistoryForEachContinuityBoundary)
{
    RegistryFixture resources;
    const RenderResourceHandle mesh =
        resources.Add({7}, RenderResourceKind::Mesh, true);

    const auto verifyReset = [&](uint64 worldRevision,
                                 uint64 temporalEpoch,
                                 bool discontinuity,
                                 bool surfaceChange)
    {
        RenderScene scene;
        scene.SetSurfaceCompatibilityKey(1);
        EXPECT_TRUE(Apply(scene,
                          resources.registry,
                          1,
                          1,
                          1,
                          false,
                          MakePrimitive(mesh))
                        .IsApplied());
        scene.MarkAcceptedFrameRendered();
        if (surfaceChange)
        {
            scene.SetSurfaceCompatibilityKey(2);
        }
        const RenderFrameApplyResult result = Apply(
            scene,
            resources.registry,
            2,
            worldRevision,
            temporalEpoch,
            discontinuity,
            MakePrimitive(mesh, {}, {2, 0, 0}));
        EXPECT_TRUE(result.IsApplied());
        EXPECT_TRUE(result.temporalHistoryReset);
        EXPECT_EQ(scene.GetObject(0).previousWorldMatrixValid, 0U);
    };

    verifyReset(2, 1, false, false);
    verifyReset(1, 2, false, false);
    verifyReset(1, 1, true, false);
    verifyReset(1, 1, false, true);
}

TEST(RenderSceneValidation, ReplacedOrRejectedPacketDoesNotAdvancePreviousState)
{
    RegistryFixture resources;
    const RenderResourceHandle mesh =
        resources.Add({8}, RenderResourceKind::Mesh, true);
    RenderScene scene;
    ASSERT_TRUE(Apply(scene,
                      resources.registry,
                      20,
                      1,
                      1,
                      false,
                      MakePrimitive(mesh, {}, {1, 0, 0}))
                    .IsApplied());
    scene.MarkAcceptedFrameRendered();
    ASSERT_TRUE(Apply(scene,
                      resources.registry,
                      21,
                      1,
                      1,
                      false,
                      MakePrimitive(mesh, {}, {2, 0, 0}))
                    .IsApplied());
    ASSERT_TRUE(Apply(scene,
                      resources.registry,
                      22,
                      1,
                      1,
                      false,
                      MakePrimitive(mesh, {}, {3, 0, 0}))
                    .IsApplied());
    EXPECT_EQ(Vec3(scene.GetObject(0).previousWorldMatrix[3]),
              (Vec3{1, 0, 0}));
    EXPECT_EQ(scene.GetLastRenderedFrameSequence(), 20U);

    const RenderResourceHandle stale{mesh.slot, mesh.generation + 1};
    EXPECT_EQ(Apply(scene,
                    resources.registry,
                    23,
                    1,
                    1,
                    false,
                    MakePrimitive(stale))
                  .code,
              RenderFrameApplyCode::StaleRequiredHandle);
    EXPECT_EQ(scene.GetLastRenderedFrameSequence(), 20U);
    EXPECT_EQ(scene.GetAcceptedHeader().sequence, 22U);
}

TEST(RenderSceneValidation, StampsExactResourceClosureTransactionally)
{
    RegistryFixture resources;
    const RenderResourceHandle texture =
        resources.Add({20}, RenderResourceKind::Texture, true);
    const RenderResourceHandle material = resources.Add(
        {21}, RenderResourceKind::Material, true, {texture});

    GPUCompletionToken completion;
    ASSERT_TRUE(InsertGPUCompletionPoint(
        completion,
        GPUCompletionPoint{GPUQueueDomain::Graphics, 17}));
    // A root can also occur as a dependency and be repeated in either role.
    const std::vector<RenderResourceHandle> roots{material, texture, material, {}, texture};
    ASSERT_TRUE(resources.registry.MergeLastUseClosure(roots, completion));
    EXPECT_EQ(resources.registry.GetLastUse(material).count, 1U);
    EXPECT_EQ(resources.registry.GetLastUse(material).points[0].value, 17U);
    EXPECT_EQ(resources.registry.GetLastUse(texture).points[0].value, 17U);

    const std::vector<RenderResourceHandle> staleRoots{
        material, texture, RenderResourceHandle{material.slot, material.generation + 1}};
    GPUCompletionToken later;
    ASSERT_TRUE(InsertGPUCompletionPoint(
        later,
        GPUCompletionPoint{GPUQueueDomain::Graphics, 99}));
    EXPECT_FALSE(resources.registry.MergeLastUseClosure(staleRoots, later));
    EXPECT_EQ(resources.registry.GetLastUse(material).points[0].value, 17U);
    EXPECT_EQ(resources.registry.GetLastUse(texture).points[0].value, 17U);
}

TEST(RenderSceneValidation,
     PersistentDatabaseRejectsDuplicateObjectIdsWithoutSceneMutation)
{
    RegistryFixture resources;
    MeshUploadCreateInfo createInfo;
    createInfo.indexCount = 3;
    const RenderResourceHandle mesh = resources.AddMeshWithMetadata(
        {30}, createInfo, {{0, 3, 0, MeshUploadPrimitiveTopology::Triangles}});
    RenderScene scene;
    ASSERT_TRUE(Apply(scene,
                      resources.registry,
                      1,
                      1,
                      1,
                      false,
                      MakePrimitive(mesh, {}, {1.0F, 0.0F, 0.0F}))
                    .IsApplied());
    const RenderDrawPacketCacheStats beforeCache =
        scene.GetDrawPacketCacheStats();
    ASSERT_EQ(scene.GetAcceptedHeader().sequence, 1U);
    ASSERT_EQ(scene.GetObjectCount(), 1U);

    RenderPrimitiveSnapshot first = MakePrimitive(
        mesh, {}, {2.0F, 0.0F, 0.0F});
    RenderPrimitiveSnapshot duplicate = MakePrimitive(
        mesh, {}, {3.0F, 0.0F, 0.0F});
    first.objectId = 99;
    duplicate.objectId = 99;
    first.source.entitySlot = 99;
    duplicate.source.entitySlot = 99;
    RenderSceneUpdateBatch invalidBatch;
    invalidBatch.targetSceneRevision = 2;
    invalidBatch.fullReset = true;
    invalidBatch.primitives.push_back(
        {RenderSceneMutationOperation::Upsert, 99, std::move(first)});
    invalidBatch.primitives.push_back(
        {RenderSceneMutationOperation::Upsert, 99, std::move(duplicate)});
    RenderSceneDatabase invalidDatabase;
    EXPECT_EQ(invalidDatabase.Apply(invalidBatch).code,
              RenderSceneUpdateApplyCode::InvalidMutation);
    EXPECT_EQ(invalidDatabase.GetRevision(), 0U);

    EXPECT_EQ(scene.GetAcceptedHeader().sequence, 1U);
    EXPECT_EQ(scene.GetObjectCount(), 1U);
    EXPECT_EQ(Vec3(scene.GetObject(0).worldMatrix[3]),
              (Vec3{1.0F, 0.0F, 0.0F}));
    const RenderDrawPacketCacheStats afterCache =
        scene.GetDrawPacketCacheStats();
    EXPECT_EQ(afterCache.entryCount, beforeCache.entryCount);
    EXPECT_EQ(afterCache.resolveCount, beforeCache.resolveCount);
    EXPECT_EQ(afterCache.entryCreationCount, beforeCache.entryCreationCount);
}
