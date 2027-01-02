#include "RayTracing/SceneGIAdaptiveHistory.h"
#include "RayTracing/SceneGIMaterial.h"
#include "RayTracing/SceneGIScreenSlots.h"
#include "RayTracing/SceneGISurfaceIdentity.h"
#include "Render/RayTracing/RayTracingScene.h"
#include "Render/RayTracing/RayTracingSceneManager.h"
#include "Render/Renderer/RenderScene.h"
#include "RenderContracts/ResourceUploadRequest.h"
#include "Resources/RenderRetirementQueue.h"
#include "Runtime/RenderResourceStatusTable.h"
#include "../Common/RenderGraphValidationAccess.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <utility>
#include <variant>
#include <vector>

namespace RVX
{
namespace SceneGIAdaptive
{
    // Exercise the real imports, observer and presentation state machine
    // without needing a device capable of tracing the rest of the GI frame.
    struct HistoryTestAccess
    {
        static bool Begin(History& owner, Recording& recording, RenderGraph& graph,
                          Detail::Identity key, uint64 frame, uint64 prior,
                          RHITextureRef first, RHITextureRef second)
        {
            if (owner.NeedsStorage(nullptr, key.extent))
            {
                owner.Invalidate();
                owner.m_guides = {std::move(first), std::move(second)};
            }
            RenderFeatureGraphBuilder builder(graph);
            std::string error;
            return owner.Register(recording, graph, builder, std::move(key), frame, prior, error);
        }

        static auto Observer(const Recording& recording) { return recording.m_receipt; }
        static bool Empty(const History& owner)
        {
            return !owner.m_pending && !owner.m_sequence && !owner.m_guides[0] && !owner.m_guides[1];
        }
    };
}

namespace
{
    class AdaptiveGuide final : public RHITexture
    {
    public:
        explicit AdaptiveGuide(RenderOutputExtent size) : m_size(size) {}
        uint32 GetWidth() const override { return m_size.width; }
        uint32 GetHeight() const override { return m_size.height; }
        uint32 GetDepth() const override { return 1; }
        uint32 GetMipLevels() const override { return 1; }
        uint32 GetArraySize() const override { return 1; }
        RHIFormat GetFormat() const override { return RHIFormat::RGBA32_UINT; }
        RHITextureUsage GetUsage() const override
        {
            return RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess;
        }
        RHITextureDimension GetDimension() const override { return RHITextureDimension::Texture2D; }
        RHISampleCount GetSampleCount() const override { return RHISampleCount::Count1; }
    private:
        RenderOutputExtent m_size;
    };

    class AdaptiveHistoryValidation : public ::testing::Test
    {
    protected:
        using Access = SceneGIAdaptive::HistoryTestAccess;
        using Recording = SceneGIAdaptive::Recording;
        SceneGIAdaptive::History history;
        RenderGraph graph;
        SceneGIAdaptive::Detail::Identity key;

        void SetUp() override
        {
            key.extent = {17, 9};
            key.view = {8, 10, 0, ViewRole::Main};
            key.configuration = key.surface = key.epoch = key.cut = 1;
            key.database = key.world = key.resources = key.scene = 2;
            key.seed = 2713;
            key.sampling.gatherProbes = true;
            key.sampling.adaptiveMode = RenderSceneGIAdaptiveMode::Observe;
            key.lights.emplace_back().value.lightId = 7;
        }

        Recording Begin(uint64 frame, uint64 previous)
        {
            Recording recording;
            const auto size = SceneGIAdaptive::Detail::Half(key.extent);
            EXPECT_TRUE(Access::Begin(history, recording, graph, key, frame, previous,
                RHITextureRef(new AdaptiveGuide(size)), RHITextureRef(new AdaptiveGuide(size))));
            return recording;
        }

        static GPUCompletionToken Token(uint64 value)
        {
            GPUCompletionToken result;
            result.count = 1;
            result.points[0] = {GPUQueueDomain::Graphics, value};
            return result;
        }

        bool Present(Recording& recording, uint64 signal, bool accepted = true)
        {
            const auto passCopy = recording;
            passCopy.MarkRecorded();
            Access::Observer(recording)->OnRenderGraphSubmitted(Token(signal));
            return history.Presented(recording, accepted, Token(signal));
        }

        RHITexture* Texture(RGTextureHandle handle)
        {
            return RenderGraphValidationAccess::GetTexture(graph, handle);
        }
    };

    TEST_F(AdaptiveHistoryValidation, ColdImportsAreDistinctAndOnlyAcceptedSubmissionsSwapTheSlots)
    {
        constexpr uint64 frame = (uint64{1} << 32u) + 23;
        auto first = Begin(frame, 0);
        ASSERT_EQ(first.sourceFrame, 0u);
        auto* a = Texture(first.previous);
        auto* b = Texture(first.current);
        ASSERT_NE(a, nullptr);
        ASSERT_NE(b, nullptr);
        EXPECT_NE(a, b);
        EXPECT_EQ(a->GetWidth(), 9u);
        EXPECT_EQ(a->GetHeight(), 5u);
        EXPECT_TRUE(first.Matches(a, b));
        EXPECT_FALSE(first.Matches(a, a));
        EXPECT_FALSE(first.Matches(b, a));
        EXPECT_FALSE(first.Matches(nullptr, b));
        EXPECT_EQ(graph.GetRealizedAccess(first.previous), MakeRHITextureAccessSnapshot(RHIResourceState::Undefined));
        Present(first, 9);
        auto second = Begin(frame + 1, frame);
        EXPECT_EQ(second.sourceFrame, frame);
        EXPECT_TRUE(second.Matches(b, a));
        const auto expected = MakeRHITextureAccessSnapshot(
            RHIResourceState::ShaderResource, RHIShaderStage::Compute, GPUQueueDomain::Graphics);
        EXPECT_EQ(graph.GetRealizedAccess(second.previous), expected);
        EXPECT_EQ(graph.GetRealizedAccess(second.current), expected);
        Present(second, 10, false);
        EXPECT_TRUE(Access::Empty(history));
        EXPECT_FALSE(history.Presented(second, true, Token(10)));
        auto fresh = Begin(frame + 2, frame + 1);
        EXPECT_EQ(fresh.sourceFrame, 0u);
        EXPECT_NE(Texture(fresh.previous), a);
        EXPECT_NE(Texture(fresh.current), b);
        Present(fresh, 11);
        history.Reject(second); // A late decision from a discarded chain is harmless.
        auto next = Begin(frame + 3, frame + 2);
        EXPECT_EQ(next.sourceFrame, frame + 2);
        history.Reject(fresh); // A rejected predecessor revokes its pending descendant.
        EXPECT_FALSE(history.Presented(next, true, Token(12)));
        EXPECT_TRUE(Access::Empty(history));
    }

    TEST_F(AdaptiveHistoryValidation, ARealPresentCannotOverrideWrongOrLostGraphCompletion)
    {
        for (uint32 fault = 0; fault < 5u; ++fault)
        {
            auto candidate = Begin(101, 0);
            candidate.MarkRecorded();
            const auto observer = Access::Observer(candidate);
            observer->OnRenderGraphSubmitted(Token(77));
            auto actual = Token(77);
            if (fault == 0) actual.count = 0;
            if (fault == 1) actual.count = 2;
            if (fault == 2) actual.points[0].domain = GPUQueueDomain::Compute;
            if (fault == 3) ++actual.points[0].value;
            if (fault == 4) observer->OnRenderGraphDeviceLost();
            EXPECT_FALSE(history.Presented(candidate, true, actual));
            EXPECT_TRUE(Access::Empty(history));
        }
        auto fresh = Begin(102, 101);
        EXPECT_EQ(fresh.sourceFrame, 0u);
        EXPECT_TRUE(Present(fresh, 78));
    }

    TEST_F(AdaptiveHistoryValidation, RequiresRecordedPlanAndExactlyOneTerminalGraphicsSignal)
    {
        for (uint32 fault = 0; fault < 11; ++fault)
        {
            SCOPED_TRACE(fault);
            auto candidate = Begin(10, 0);
            const auto observer = Access::Observer(candidate);
            if (fault != 0) candidate.MarkRecorded();
            auto token = Token(55);
            if (fault == 1) token.count = 0;
            if (fault == 2) token.count = 2;
            if (fault == 3) token.points[0].domain = GPUQueueDomain::Compute;
            if (fault == 4) token.points[0].value = 0;
            if (fault != 5) observer->OnRenderGraphSubmitted(token);
            if (fault == 6) observer->OnRenderGraphSubmitted(token);
            if (fault == 7) observer->OnRenderGraphAborted();
            if (fault == 8) observer->OnRenderGraphDeviceLost();
            if (fault == 9) candidate.MarkRecorded();
            if (fault == 10) ++candidate.current.recordingGeneration;
            EXPECT_FALSE(history.Presented(candidate, true, Token(55)));
            ASSERT_TRUE(Access::Empty(history));
        }
        auto dropped = Begin(11, 10);
        auto next = Begin(12, 11); // Previous recording never submitted or presented.
        EXPECT_EQ(next.sourceFrame, 0u);
        EXPECT_NE(Texture(next.previous), Texture(dropped.previous));
        Present(dropped, 56);
        Present(next, 57);
        auto current = Begin(13, 12);
        EXPECT_EQ(current.sourceFrame, 12u);
        Access::Observer(next)->OnRenderGraphDeviceLost();
        EXPECT_FALSE(current.Matches(Texture(current.previous), Texture(current.current)));
        Present(current, 58);
        EXPECT_TRUE(Access::Empty(history));
    }

    TEST_F(AdaptiveHistoryValidation, CurrentWorldAndLightingMustMatchTheImmediatePredecessor)
    {
        const auto original = key;
        const auto changed = [&](auto edit)
        {
            history.Invalidate();
            key = original;
            auto first = Begin(20, 0);
            Present(first, 1);
            edit(key);
            auto cold = Begin(21, 20);
            EXPECT_EQ(cold.sourceFrame, 0u);
            Present(cold, 2);
            auto warm = Begin(22, 21);
            EXPECT_EQ(warm.sourceFrame, 21u);
        };
        changed([](auto& k) { ++k.scene; });
        changed([](auto& k) { ++k.database; });
        changed([](auto& k) { ++k.world; });
        changed([](auto& k) { ++k.resources; });
        changed([](auto& k) { ++k.view.cameraEntityPacked; });
        changed([](auto& k) { ++k.epoch; });
        changed([](auto& k) { ++k.cut; });
        changed([](auto& k) { ++k.configuration; });
        changed([](auto& k) { ++k.surface; });
        changed([](auto& k) { ++k.extent.width; });
        changed([](auto& k) { ++k.seed; });
        changed([](auto& k) { k.sampling.adaptiveMode = RenderSceneGIAdaptiveMode::Reuse; });
        changed([](auto& k) { k.sampling.opacityOnly = true; });
        changed([](auto& k) { k.lights[0].value.normalizedIntensity += 1; });
        changed([](auto& k) { k.lights[0].value.position.x += 1; });
        changed([](auto& k) { ++k.environment.instance.value; });
        changed([](auto& k) { ++k.environment.range.baseMipLevel; });
        changed([](auto& k) { k.iblIntensity += 0.1f; });
        history.Invalidate();
        auto cold = Begin(30, 0);
        Present(cold, 3);
        auto gap = Begin(32, 30);
        EXPECT_EQ(gap.sourceFrame, 0u);
        Present(gap, 4);
        auto denied = Begin(33, 0);
        EXPECT_EQ(denied.sourceFrame, 0u);
    }

    TEST_F(AdaptiveHistoryValidation, RejectsAliasedAndMalformedStorage)
    {
        Recording recording;
        RHITextureRef correct(new AdaptiveGuide({9, 5}));
        EXPECT_FALSE(Access::Begin(history, recording, graph, key, 1, 0, correct, correct));
        EXPECT_TRUE(Access::Empty(history));
        EXPECT_FALSE(Access::Begin(history, recording, graph, key, 1, 0, correct, {}));
        EXPECT_FALSE(Access::Begin(history, recording, graph, key, 1, 0, correct,
                                   RHITextureRef(new AdaptiveGuide({8, 4}))));
        EXPECT_FALSE(recording.previous.IsValid());
        EXPECT_FALSE(recording.current.IsValid());
    }

    RayTracingSceneBuildPlan MakePlan()
    {
        RayTracingSceneBuildPlan plan;
        RayTracingBLASBuild build;
        build.key.mesh = {7u, 3u};
        build.key.meshId = (static_cast<uint64>(7u) << 32u) | 3u;
        build.key.meshContentRevision = 41u;
        build.key.submeshIndex = 2u;
        plan.blasBuilds.push_back(build);

        RayTracingTLASInstance instance;
        instance.blasIndex = 0u;
        instance.entityId = 101u;
        instance.materialId = 303u;
        instance.desc.instanceMask = 0x7Fu;
        instance.desc.flags = RHIRayTracingInstanceFlags::ForceNoOpaque;
        instance.alphaTest.enabled = true;
        instance.alphaTest.status = RayTracingMaskedMetadataStatus::Complete;
        instance.alphaTest.baseColorUVSet = 1u;
        instance.alphaTest.baseColorTextureId = 909u;
        plan.instances.push_back(instance);
        return plan;
    }

    TEST(RayTracingSceneLifecycleValidation,
         StructuralSignatureIgnoresTransformOnlyChanges)
    {
        RayTracingSceneBuildPlan plan = MakePlan();
        const RayTracingTLASStructuralSignature initial =
            BuildRayTracingTLASStructuralSignature(plan);

        plan.instances.front().desc.transform[0] = 42.0f;
        const RayTracingTLASStructuralSignature moved =
            BuildRayTracingTLASStructuralSignature(plan);

        EXPECT_EQ(initial, moved);
    }

    TEST(RayTracingSceneLifecycleValidation,
         PriorSubmissionProvesOnlyTheExactTopLevelStorage)
    {
        const RHIResourceInstanceId original{41u};
        const RHIResourceInstanceId replacement{43u};
        RayTracingSceneExecutionReceipt receipt;
        EXPECT_FALSE(receipt.HasSubmittedTopLevelStorage(original));

        receipt.topLevelStorageId = original;
        EXPECT_FALSE(receipt.HasSubmittedTopLevelStorage(original));
        receipt.submitted = true;
        EXPECT_TRUE(receipt.HasSubmittedTopLevelStorage(original));
        EXPECT_FALSE(receipt.HasSubmittedTopLevelStorage(replacement));
        EXPECT_FALSE(receipt.HasSubmittedTopLevelStorage({}));

        receipt.topLevelStorageId = replacement;
        EXPECT_TRUE(receipt.HasSubmittedTopLevelStorage(replacement));
        EXPECT_FALSE(receipt.HasSubmittedTopLevelStorage(original));
    }

    TEST(RayTracingSceneLifecycleValidation,
         RasterRecipesPrepareAccelerationStructuresOnlyForExplicitRayTracing)
    {
        EXPECT_FALSE(ShouldPrepareRayTracingScene(
            RenderPipelineRecipe::ForwardStandard, false, false, false));
        EXPECT_FALSE(ShouldPrepareRayTracingScene(
            RenderPipelineRecipe::DeferredQuality, false, false, false));
        EXPECT_TRUE(ShouldPrepareRayTracingScene(
            RenderPipelineRecipe::DeferredQuality, true, false, false));
        EXPECT_TRUE(ShouldPrepareRayTracingScene(
            RenderPipelineRecipe::ForwardStandard, false, true, false));
        EXPECT_TRUE(ShouldPrepareRayTracingScene(
            RenderPipelineRecipe::ForwardStandard, false, false, true));
        EXPECT_TRUE(ShouldPrepareRayTracingScene(
            RenderPipelineRecipe::HybridRayTracing, false, false, false));
    }

    TEST(RayTracingSceneLifecycleValidation,
         StructuralSignatureChangesForMeshContentRevision)
    {
        RayTracingSceneBuildPlan plan = MakePlan();
        const RayTracingTLASStructuralSignature initial =
            BuildRayTracingTLASStructuralSignature(plan);

        ++plan.blasBuilds.front().key.meshContentRevision;
        const RayTracingTLASStructuralSignature changed =
            BuildRayTracingTLASStructuralSignature(plan);

        EXPECT_NE(initial, changed);
    }

    TEST(RayTracingSceneLifecycleValidation,
         StructuralSignatureChangesForMaskedMaterialLayout)
    {
        RayTracingSceneBuildPlan plan = MakePlan();
        const RayTracingTLASStructuralSignature initial =
            BuildRayTracingTLASStructuralSignature(plan);

        plan.instances.front().alphaTest.baseColorUVSet = 0u;
        const RayTracingTLASStructuralSignature changed =
            BuildRayTracingTLASStructuralSignature(plan);

        EXPECT_NE(initial, changed);
    }

    TEST(RayTracingSceneLifecycleValidation,
         CompactionCannotPublishBeforeCopyCompletion)
    {
        EXPECT_FALSE(IsRayTracingBLASCompactionPublished(
            RayTracingBLASCompactionStatus::QueryRecorded));
        EXPECT_FALSE(IsRayTracingBLASCompactionPublished(
            RayTracingBLASCompactionStatus::AwaitingCopyCompletion));
        EXPECT_TRUE(IsRayTracingBLASCompactionPublished(
            RayTracingBLASCompactionStatus::Compacted));
    }

    TEST(RayTracingSceneLifecycleValidation,
         CompactionAbortReturnsOnlyRecordedWorkToRetryableStages)
    {
        EXPECT_EQ(RayTracingBLASCompactionStatus::AwaitingQueryRecord,
                  ReleaseUnsubmittedRayTracingBLASCompaction(
                      RayTracingBLASCompactionStatus::QueryRecorded));
        EXPECT_EQ(RayTracingBLASCompactionStatus::ReadyToRecordCopy,
                  ReleaseUnsubmittedRayTracingBLASCompaction(
                      RayTracingBLASCompactionStatus::CopyRecorded));
        EXPECT_EQ(RayTracingBLASCompactionStatus::AwaitingCopyCompletion,
                  ReleaseUnsubmittedRayTracingBLASCompaction(
                      RayTracingBLASCompactionStatus::AwaitingCopyCompletion));
    }

    TEST(RayTracingSceneLifecycleValidation,
         CompactionOnlyTreatsAcceptedSubmissionStagesAsBound)
    {
        EXPECT_FALSE(IsRayTracingBLASCompactionSubmissionBound(
            RayTracingBLASCompactionStatus::QueryRecorded));
        EXPECT_TRUE(IsRayTracingBLASCompactionSubmissionBound(
            RayTracingBLASCompactionStatus::AwaitingQueryCompletion));
        EXPECT_FALSE(IsRayTracingBLASCompactionSubmissionBound(
            RayTracingBLASCompactionStatus::CopyRecorded));
        EXPECT_TRUE(IsRayTracingBLASCompactionSubmissionBound(
            RayTracingBLASCompactionStatus::AwaitingCopyCompletion));
    }

    TEST(RayTracingSceneLifecycleValidation,
         CompactionRejectsZeroOversizedAndUnalignedReadbackSizes)
    {
        EXPECT_EQ(RayTracingBLASCompactedSizeDisposition::Invalid,
                  ClassifyRayTracingBLASCompactedSize(4096u, 0u));
        EXPECT_EQ(RayTracingBLASCompactedSizeDisposition::Invalid,
                  ClassifyRayTracingBLASCompactedSize(4096u, 4352u));
        EXPECT_EQ(RayTracingBLASCompactedSizeDisposition::Invalid,
                  ClassifyRayTracingBLASCompactedSize(4096u, 1025u));
        EXPECT_EQ(RayTracingBLASCompactedSizeDisposition::Unchanged,
                  ClassifyRayTracingBLASCompactedSize(4096u, 4096u));
        EXPECT_EQ(RayTracingBLASCompactedSizeDisposition::Compactable,
                  ClassifyRayTracingBLASCompactedSize(4096u, 2048u));
    }

    class SceneGITexture final : public RHITexture
    {
    public:
        explicit SceneGITexture(RHIFormat format) : m_format(format) {}
        uint32 GetWidth() const override { return 4; }
        uint32 GetHeight() const override { return 4; }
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

    class SceneGIStream final : public RHIBuffer
    {
    public:
        explicit SceneGIStream(uint32 stride, uint64 count = 3, bool pageStream = false)
            : m_stride(stride), m_count(count), m_pageStream(pageStream) {}
        uint64 GetSize() const override { return m_count * m_stride; }
        uint32 GetStride() const override { return m_stride; }
        RHIBufferUsage GetUsage() const override
        {
            if (m_pageStream)
                return RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource | RHIBufferUsage::CopyDst;
            return RHIBufferUsage::AccelerationStructureInput | RHIBufferUsage::DeviceAddress |
                   RHIBufferUsage::ShaderResource | (m_stride == 4 ? RHIBufferUsage::Index : RHIBufferUsage::Vertex);
        }
        RHIMemoryType GetMemoryType() const override { return RHIMemoryType::Default; }
        void* Map() override { return nullptr; }
        void Unmap() override {}

    private:
        uint32 m_stride;
        uint64 m_count;
        bool m_pageStream;
    };

    class SceneGIMaterialValidation : public ::testing::Test
    {
    protected:
        using Slot = MaterialUploadTextureSlot;
        using State = RenderResourcePublicState;
        using Writer = RenderStatusWriter;
        using Flag = RayTracingMaterialMetadataFlags;
        using Attribute = RayTracingInstanceAlphaMetadataFlags;
        using MaterialRow = RayTracingInstanceMaterialMetadata;
        using GeometryRow = RayTracingInstanceAlphaMetadata;

        void SetUp() override
        {
            ASSERT_TRUE(registry.Initialize(&status, &retirement));
        }

        void TearDown() override
        {
            // No GPU work was submitted. Drop the registry's committed test
            // resources while its status table and retirement queue are alive.
            registry.Shutdown();
            EXPECT_EQ(registry.GetEntryCount(), 0u);
        }

        void Begin(RenderResourceHandle h, RenderResourceKind kind,
                   const std::vector<RenderResourceHandle>& dependencies)
        {
            ASSERT_TRUE(status.CompareExchange({h.slot, 0}, {0, State::Released},
                                               {1, State::Reserved}, Writer::Update));
            ASSERT_TRUE(status.CompareExchange(h, {1, State::Reserved}, {1, State::UploadQueued}, Writer::Update));
            ASSERT_TRUE(status.CompareExchange(h, {1, State::UploadQueued}, {1, State::Uploading}, Writer::Render));
            ASSERT_TRUE(registry.BeginPending(h, kind, dependencies, AssetId{h.slot}));
        }

        void Commit(RenderResourceHandle h)
        {
            ASSERT_TRUE(registry.Commit(h));
            ASSERT_TRUE(status.CompareExchange(h, {1, State::Uploading},
                {1, State::GPUReady, RenderResourceFailureCode::None, registry.GetContentRevision(h)}, Writer::Render));
        }

        void Texture(RenderResourceHandle h, RHIFormat format = RHIFormat::RGBA8_UNORM)
        {
            ASSERT_NO_FATAL_FAILURE(Begin(h, RenderResourceKind::Texture, {}));
            ASSERT_TRUE(registry.SetPendingTexture(h, RHITextureRef(new SceneGITexture(format)), 64));
            ASSERT_NO_FATAL_FAILURE(Commit(h));
        }

        void MeshStreams(RenderResourceHandle mesh, bool includeUV1, float32 mark = 0.0f)
        {
            using Stream = RenderMeshBufferSemantic;
            ASSERT_NO_FATAL_FAILURE(Begin(mesh, RenderResourceKind::Mesh, {}));
            MeshUploadCreateInfo info;
            info.vertexCount = info.indexCount = 3;
            info.hasTangentBasis = true;
            if (mark == 0.0f)
            {
                ASSERT_TRUE(registry.SetPendingMeshMetadata(mesh, info, {}));
            }
            else
            {
                const std::array<Vec3, 3> positions{};
                const std::array<Vec2, 3> marks{Vec2(mark, 0.0f), Vec2(mark, 0.0f), Vec2(mark, 0.0f)};
                const std::array<uint32, 3> indices{0, 1, 2};
                MeshUploadPayload payload;
                payload.createInfo = info;
                const auto append = [&payload](const auto& values) -> UploadByteRange
                {
                    const auto bytes = std::as_bytes(std::span(values));
                    const auto* first = reinterpret_cast<const uint8*>(bytes.data());
                    const UploadByteRange range{payload.bytes.size(), bytes.size(), sizeof(values[0])};
                    payload.bytes.insert(payload.bytes.end(), first, first + bytes.size());
                    return range;
                };
                payload.positionRange = append(positions);
                payload.uv1Range = append(marks);
                payload.indexRange = append(indices);
                ASSERT_TRUE(registry.SetPendingMeshMetadata(mesh, payload));
            }
            for (auto stream : {Stream::Position, Stream::Index, Stream::Normal,
                                Stream::Tangent, Stream::UV, Stream::UV1})
            {
                if (stream == Stream::UV1 && !includeUV1)
                    continue;
                const uint32 stride = stream == Stream::Index ? 4u : stream == Stream::Tangent ? 16u :
                    (stream == Stream::UV || stream == Stream::UV1) ? 8u : 12u;
                ASSERT_TRUE(registry.AddPendingMeshBuffer(mesh, stream,
                    RHIBufferRef(new SceneGIStream(stride)), 3u * stride));
            }
            ASSERT_NO_FATAL_FAILURE(Commit(mesh));
        }

        // CPU-only stand-ins for the seven independently owned streams. This
        // fixture drives registry publication and RT planning, not GPU execution.
        struct PagedStreams
        {
            RHIBufferRef position, index, normal, tangent, uv, leaves, triangles;
        };

        void PublishPagedMesh(RenderResourceHandle mesh, uint64 revision, PagedStreams& streams)
        {
            using Semantic = RenderMeshBufferSemantic;
            ResourceUploadRequestCreateInfo info;
            info.schemaVersion = RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_VERSION_V6;
            info.sequence = revision;
            info.sourceRevision = revision;
            info.assetId = AssetId{91};
            info.handle = mesh;
            info.kind = RenderResourceKind::Mesh;
            auto& payload = info.payload.emplace<MeshUploadPayload>();
            payload.createInfo.vertexCount = 4;
            payload.createInfo.indexCount = 6;
            payload.createInfo.boundsMin = Vec3{0.0f};
            payload.createInfo.boundsMax = Vec3{1.0f};
            payload.createInfo.hasTangentBasis = true;
            payload.submeshes.push_back({0, 6, 0});
            const auto append = [&](const auto& rows)
            {
                const size_t offset = payload.bytes.size();
                const size_t size = rows.size() * sizeof(rows[0]);
                payload.bytes.resize(offset + size);
                std::memcpy(payload.bytes.data() + offset, rows.data(), size);
                return UploadByteRange{offset, size, sizeof(rows[0])};
            };
            using Point = std::array<float32, 3>;
            payload.indexRange = append(std::array<uint32, 6>{0, 1, 2, 2, 1, 3});
            payload.positionRange = append(std::array<Point, 4>{{
                {0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0}}});
            std::array<Point, 4> normals;
            normals.fill({0, 0, 1});
            payload.normalRange = append(normals);
            std::array<std::array<float32, 4>, 4> tangents;
            tangents.fill({1, 0, 0, 1});
            payload.tangentRange = append(tangents);
            payload.uvRange = append(std::array<std::array<float32, 2>, 4>{{
                {0, 0}, {1, 0}, {0, 1}, {1, 1}}});
            auto& vg = payload.virtualGeometry.emplace();
            vg.modelDigest[0] = 1;
            vg.meshDigest[0] = 2;
            vg.directoryDigest[0] = 3;
            vg.streamGeneration = revision + 100;
            vg.meshIndex = 2;
            vg.materialId = 7; // Cooked section ordinal, not an instance's material handle.
            vg.firstPage = 4;
            vg.pageCount = 1;
            vg.leaves = append(std::array{VirtualGeometryUploadLeaf{{0, 0, 0}, 2, {1, 1, 0}, 4}});
            vg.triangles = append(std::array{
                VirtualGeometryUploadTriangle{{0, 1, 2}, 0}, VirtualGeometryUploadTriangle{{2, 1, 3}, 0}});
            info.declaredPayloadBytes = payload.bytes.size() + sizeof(MeshUploadSubmesh);
            const auto upload = ResourceUploadRequest::Create(std::move(info));
            ASSERT_TRUE(upload.request);
            const auto& source = std::get<MeshUploadPayload>(upload.request->GetPayload());
            ASSERT_TRUE(source.virtualGeometry);
            const uint32 g = mesh.generation;
            ASSERT_TRUE(status.CompareExchange({mesh.slot, g - 1}, {g - 1, State::Released},
                                               {g, State::Reserved}, Writer::Update));
            ASSERT_TRUE(status.CompareExchange(mesh, {g, State::Reserved}, {g, State::UploadQueued}, Writer::Update));
            ASSERT_TRUE(status.CompareExchange(mesh, {g, State::UploadQueued}, {g, State::Uploading}, Writer::Render));
            ASSERT_TRUE(registry.BeginPending(mesh, RenderResourceKind::Mesh, {}, upload.request->GetAssetId(),
                                              RenderResourceContentOperation::Create, revision));
            ASSERT_TRUE(registry.SetPendingMeshMetadata(mesh, source));
            const auto bind = [&](Semantic semantic, UploadByteRange range, RHIBufferRef& buffer)
            {
                const bool page = semantic == Semantic::VirtualGeometryLeaves ||
                                  semantic == Semantic::VirtualGeometryTriangles;
                buffer = RHIBufferRef(new SceneGIStream(range.stride, range.size / range.stride, page));
                return registry.AddPendingMeshBuffer(mesh, semantic, buffer, range.size);
            };
            ASSERT_TRUE(bind(Semantic::Position, source.positionRange, streams.position));
            ASSERT_TRUE(bind(Semantic::Index, source.indexRange, streams.index));
            ASSERT_TRUE(bind(Semantic::Normal, source.normalRange, streams.normal));
            ASSERT_TRUE(bind(Semantic::Tangent, source.tangentRange, streams.tangent));
            ASSERT_TRUE(bind(Semantic::UV, source.uvRange, streams.uv));
            ASSERT_TRUE(bind(Semantic::VirtualGeometryLeaves, source.virtualGeometry->leaves, streams.leaves));
            ASSERT_TRUE(bind(Semantic::VirtualGeometryTriangles, source.virtualGeometry->triangles, streams.triangles));
            EXPECT_FALSE(registry.ResolveVirtualGeometryBuffers(mesh));
            EXPECT_FALSE(registry.ResolveMesh(mesh));
            // Simulate only the registry's submission marker. No real command
            // list, completed fence, acceleration structure or draw is claimed.
            GPUCompletionToken simulated;
            simulated.count = 1;
            simulated.points[0] = {GPUQueueDomain::Graphics, revision};
            ASSERT_TRUE(registry.SetPendingCompletion(mesh, simulated));
            ASSERT_TRUE(registry.Commit(mesh));
            ASSERT_TRUE(status.CompareExchange(mesh, {g, State::Uploading},
                {g, State::GPUReady, RenderResourceFailureCode::None, registry.GetContentRevision(mesh)}, Writer::Render));
            const auto paged = registry.ResolveVirtualGeometryBuffers(mesh);
            ASSERT_TRUE(paged);
            EXPECT_EQ(paged->leaves, streams.leaves.Get());
            EXPECT_EQ(paged->triangles, streams.triangles.Get());
            EXPECT_EQ(paged->metadata.streamGeneration, revision + 100);
            EXPECT_EQ(paged->metadata.materialId, 7u);
            EXPECT_EQ(registry.GetCommittedSourceRevision(mesh), revision);
        }

        void CheckPagedL0(const RayTracingSceneBuildPlan& plan, RenderResourceHandle mesh,
                          const PagedStreams& streams)
        {
            ASSERT_EQ(plan.blasBuilds.size(), 1u);
            const auto& blas = plan.blasBuilds.front();
            EXPECT_EQ(blas.key.mesh, mesh);
            EXPECT_EQ(blas.key.meshId, Pack(mesh));
            EXPECT_EQ(blas.key.meshContentRevision, registry.GetContentRevision(mesh));
            EXPECT_NE(blas.key.meshContentRevision, 0u);
            EXPECT_EQ(blas.key.submeshIndex, 0u);
            EXPECT_EQ(blas.instanceCount, plan.instances.size());
            ASSERT_EQ(blas.desc.geometries.size(), 1u);
            const auto& slice = blas.desc.geometries.front().triangles;
            EXPECT_EQ(slice.vertexBuffer, streams.position.Get());
            EXPECT_EQ(slice.indexBuffer, streams.index.Get());
            EXPECT_EQ(slice.vertexStride, 12u);
            EXPECT_EQ(slice.vertexFormat, RHIFormat::RGB32_FLOAT);
            EXPECT_EQ(slice.indexFormat, RHIFormat::R32_UINT);
            EXPECT_EQ(slice.vertexOffset, 0u);
            EXPECT_EQ(slice.indexOffset, 0u);
            EXPECT_EQ(slice.vertexCount, 4u);
            EXPECT_EQ(slice.indexCount, 6u);
            for (const auto& instance : plan.instances)
            {
                EXPECT_EQ(instance.blasIndex, 0u);
                EXPECT_EQ(instance.submeshIndex, 0u);
                EXPECT_EQ(instance.geometryClassification, RayTracingGeometryClassification::Rigid);
                const auto& hit = instance.alphaTest;
                EXPECT_TRUE(hit.hasIndexBuffer && hit.hasUVBuffer && hit.hasNormalBuffer && hit.hasTangentBuffer);
                EXPECT_EQ(hit.indexBuffer, streams.index.Get());
                EXPECT_EQ(hit.normalBuffer, streams.normal.Get());
                EXPECT_EQ(hit.tangentBuffer, streams.tangent.Get());
                EXPECT_EQ(hit.uvBuffer, streams.uv.Get());
                EXPECT_EQ(hit.indexElementOffset, 0u);
                EXPECT_EQ(hit.baseVertex, 0u);
                EXPECT_EQ(hit.indexFormat, RHIFormat::R32_UINT);
            }
        }

        RayTracingSceneBuildPlan Plan(RenderResourceHandle mesh, RenderResourceHandle material,
                                      RenderMaterialMode mode, bool castsShadow = true,
                                      bool receivesShadow = true) const
        {
            RenderScene scene;
            RenderObject object;
            object.entityId = 1;
            object.drawable = true;
            object.mesh = mesh;
            object.material = material;
            object.materialModes = {mode};
            object.castsShadow = castsShadow;
            object.receivesShadow = receivesShadow;
            scene.AddObject(object);
            const std::array<uint32, 1> candidates{0};
            return BuildRayTracingSceneBuildPlan(scene, candidates, registry);
        }

        void UsePlannedUV(const RayTracingTLASInstance& instance)
        {
            const auto& alpha = instance.alphaTest;
            // Each single-instance plan has one real stream per populated
            // table. Only table index zero is valid in this fixture.
            EXPECT_TRUE(alpha.hasIndexBuffer && alpha.indexBuffer);
            EXPECT_TRUE(alpha.hasNormalBuffer && alpha.normalBuffer);
            EXPECT_TRUE(alpha.hasTangentBuffer && alpha.tangentBuffer);
            EXPECT_EQ(alpha.indexFormat, RHIFormat::R32_UINT);
            EXPECT_EQ(alpha.hasUVBuffer, alpha.uvBuffer != nullptr);
            auto g = Geometry();
            g.baseColorUVSet = alpha.baseColorUVSet;
            if (!alpha.hasUVBuffer)
            {
                g.flags &= ~static_cast<uint32>(Attribute::HasUVBuffer);
                g.uvBufferTableIndex = RVX_INVALID_INDEX;
            }
            if (alpha.enabled)
                g.flags |= static_cast<uint32>(Attribute::AlphaTestEnabled);
            g.alphaCutoff = alpha.alphaCutoff;
            g.baseColorAlpha = alpha.baseColorAlpha;
            if (alpha.hasResolvedBaseColorTexture)
            {
                g.flags |= static_cast<uint32>(Attribute::HasBaseColorTexture |
                                               Attribute::HasResolvedBaseColorTexture);
                g.baseColorTextureIdLow = static_cast<uint32>(alpha.baseColorTextureId);
                g.baseColorTextureIdHigh = static_cast<uint32>(alpha.baseColorTextureId >> 32u);
                g.baseColorTextureTableIndex = 0;
            }
            const auto& source = instance.material;
            auto m = Base({static_cast<uint32>(instance.materialId >> 32u),
                           static_cast<uint32>(instance.materialId)});
            m.flags = source.flags;
            m.sourceTextureFlags = source.sourceTextureFlags;
            m.materialFactors.z = source.alphaCutoff;
            m.baseColorFactor = source.baseColorFactor;
            ids.clear();
            if (source.baseColorTextureId)
            {
                m.baseColorTextureTableIndex = 0;
                m.baseColorTextureSampling.uvSet = source.baseColorTextureSampling.uvSet;
                ids.push_back(source.baseColorTextureId);
            }
            if (source.normalTextureId)
            {
                m.normalTextureTableIndex = static_cast<uint32>(ids.size());
                m.normalTextureSampling.uvSet = source.normalTextureSampling.uvSet;
                m.normalMapEncoding = source.normalMapEncoding;
                ids.push_back(source.normalTextureId);
            }
            materials = {m};
            geometry = {g};
            revisions = {instance.materialContentRevision};
        }

        void Publish(RenderResourceHandle h, MaterialUploadPayload payload)
        {
            std::vector<MaterialTextureSlotDefinition> slots;
            std::vector<RenderResourceHandle> dependencies;
            for (const auto& binding : payload.textureBindings)
            {
                slots.push_back({static_cast<MaterialTextureSlot>(binding.slot)});
                payload.sourceData.textureFlags |= 1u << static_cast<uint32>(binding.slot);
                if (std::find(dependencies.begin(), dependencies.end(), binding.texture) == dependencies.end())
                    dependencies.push_back(binding.texture);
            }
            payload.staticDescriptor.featureMask = GetMaterialFeatureMask(payload.sourceData, slots);
            payload.staticDescriptor.parameterLayoutHash = GetMaterialParameterLayoutHash(payload.sourceData);
            ASSERT_NO_FATAL_FAILURE(Begin(h, RenderResourceKind::Material, dependencies));
            ASSERT_TRUE(registry.SetPendingMaterialMetadata(h, payload));
            ASSERT_NO_FATAL_FAILURE(Commit(h));
        }

        static MaterialRow Base(RenderResourceHandle h)
        {
            MaterialRow m;
            m.materialIdHigh = h.slot;
            m.materialIdLow = h.generation;
            m.sourceMaterialValid = 1;
            return m;
        }

        static GeometryRow Geometry()
        {
            GeometryRow g;
            g.flags = static_cast<uint32>(Attribute::HasIndexBuffer | Attribute::IndexFormatUInt32 |
                                          Attribute::HasUVBuffer | Attribute::HasNormalBuffer |
                                          Attribute::HasTangentBuffer);
            g.indexBufferTableIndex = g.normalBufferTableIndex = 0;
            g.uvBufferTableIndex = g.tangentBufferTableIndex = 0;
            return g;
        }

        static uint64 Pack(RenderResourceHandle h)
        {
            return (static_cast<uint64>(h.slot) << 32u) | h.generation;
        }

        bool Build()
        {
            return BuildSceneGIMaterials(registry, materials, geometry, ids, records, error, revisions);
        }

        struct ScreenInputs
        {
            RenderScene scene;
            RayTracingTLASStructuralSignature topology;
            std::vector<RenderDrawItem> opaque, masked, transparent;
            RenderPassRecordContext context{};
            std::vector<SceneGIScreen::Slot> slots;

            ScreenInputs()
            {
                context.renderScene = &scene;
                context.opaqueDrawItems = &opaque;
                context.maskedDrawItems = &masked;
                context.transparentDrawItems = &transparent;
            }

            void AddReceiver(uint64 entity)
            {
                const auto& record = topology.records.front();
                RenderObject object;
                object.entityId = entity;
                object.drawable = true;
                object.mesh = record.mesh;
                object.meshContentRevision = record.meshContentRevision;
                object.previousWorldMatrixValid = 1;
                object.material = {static_cast<uint32>(record.materialId >> 32u), static_cast<uint32>(record.materialId)};
                RenderDrawItem draw;
                draw.objectIndex = static_cast<uint32>(scene.GetObjectCount());
                draw.mesh = draw.packet.geometryKey.mesh = object.mesh;
                draw.material = draw.packet.materialKey.material = object.material;
                draw.packet.objectId = entity;
                draw.packet.pipelineKey.surfacePathEligibility = SurfacePathEligibility::DeferredOpaque;
                scene.AddObject(object);
                opaque.push_back(draw);
            }
        };

        void PrepareScreen(ScreenInputs& input, float32 mark = 0.0f)
        {
            const RenderResourceHandle mesh{1,1}, mat{3,1};
            ASSERT_NO_FATAL_FAILURE(MeshStreams(mesh, true, mark));
            ASSERT_NO_FATAL_FAILURE(Publish(mat, {}));
            const auto plan = Plan(mesh, mat, RenderMaterialMode::Opaque);
            ASSERT_EQ(plan.instances.size(), 1u);
            UsePlannedUV(plan.instances.front());
            ASSERT_TRUE(Build()) << error;
            input.topology = BuildRayTracingTLASStructuralSignature(plan);
            input.AddReceiver(plan.instances.front().entityId);
        }

        bool BuildScreen(ScreenInputs& input, uint32 slotCount = 4u)
        {
            return SceneGIScreen::Detail::Build(input.context, registry, input.topology, materials,
                geometry, records, slotCount, input.slots, error);
        }

        void PublishInterfaceMesh(RenderResourceHandle mesh, bool withStream = true, bool finite = true)
        {
            ASSERT_NO_FATAL_FAILURE(Begin(mesh, RenderResourceKind::Mesh, {}));
            const Vec3 points[] = {{-1, -2, 0}, {2, 4, 0}, {0, 1, finite ? 0.0f :
                std::numeric_limits<float>::quiet_NaN()}};
            MeshUploadPayload payload;
            payload.createInfo.vertexCount = 3;
            payload.createInfo.boundsMin = Vec3(50);
            payload.createInfo.boundsMax = Vec3(51); // Deliberately stale authored bounds.
            payload.positionRange = {1, sizeof(points), sizeof(Vec3)};
            payload.bytes.resize(1 + sizeof(points));
            std::memcpy(payload.bytes.data() + 1, points, sizeof(points));
            ASSERT_TRUE(registry.SetPendingMeshMetadata(mesh, payload));
            if (withStream)
            {
                ASSERT_TRUE(registry.AddPendingMeshBuffer(mesh, RenderMeshBufferSemantic::Position,
                    RHIBufferRef(new SceneGIStream(sizeof(Vec3))), sizeof(points)));
            }
            ASSERT_NO_FATAL_FAILURE(Commit(mesh));
        }

        RenderObject InterfaceObject(uint64 entity, RenderResourceHandle mesh = {2, 1}) const
        {
            RenderObject object;
            object.drawable = true;
            object.entityId = entity;
            object.mesh = mesh;
            object.meshContentRevision = registry.GetContentRevision(mesh);
            object.material = {9, 1};
            object.materialModes = {MaterialRenderMode::Transparent};
            object.previousWorldMatrixValid = 1;
            object.bounds = AABB(Vec3(80), Vec3(81));
            return object;
        }

        static Vec3 UnpackBound(const SceneGIScreen::Slot& slot)
        {
            return {std::bit_cast<float>(slot.materialRow), std::bit_cast<float>(slot.slot),
                    std::bit_cast<float>(slot.generation)};
        }

        void ExpectScreenBlocked(ScreenInputs& input)
        {
            ASSERT_TRUE(BuildScreen(input)) << error;
            ASSERT_EQ(input.slots.size(), 4u);
            EXPECT_EQ(input.slots[0].materialRow, 0x53434e32u);
            EXPECT_EQ(input.slots[0].slot, 0u);
            EXPECT_EQ(input.slots[0].generation, 1u);
            EXPECT_EQ(input.slots[0].eligible, 4u);
            EXPECT_EQ(input.slots[3].eligible, 0u);
        }

        void Reject()
        {
            const auto before = ids;
            records.assign(1, {});
            records[0].magic = 42;
            error.clear();
            EXPECT_FALSE(Build());
            EXPECT_FALSE(error.empty());
            EXPECT_EQ(ids, before);
            ASSERT_EQ(records.size(), 1u);
            EXPECT_EQ(records.front().magic, 42u);
        }

        RenderResourceStatusTable status{2048};
        RenderRetirementQueue retirement;
        RenderResourceRegistry registry;
        std::vector<MaterialRow> materials;
        std::vector<GeometryRow> geometry;
        std::vector<uint64> revisions, ids;
        std::vector<SceneGIMaterialRecord> records;
        std::string error;
    };

    using SurfaceMode = RenderSceneGISurfaceMode;
    using SurfaceSignature = SceneGISurface::Signature;

    SurfaceSignature SurfaceKey(SurfaceMode mode = SurfaceMode::Reuse)
    {
        SurfaceSignature key;
        key.view = {9, 42, 0, ViewRole::Main};
        key.extent = {2560, 1440};
        key.surfaceGeneration = 1;
        key.configurationRevision = 4;
        key.resourceRevision = 7;
        key.sampling.gatherProbes = true;
        key.sampling.surfaceMode = mode;
        key.topology = BuildRayTracingTLASStructuralSignature(MakePlan());
        key.indices.push_back({{101}, 12, 4});
        key.uvs.push_back({{202}, 24, 8});
        key.instances.emplace_back().indexCount = 3;
        return key;
    }

    SurfaceSignature RadianceKey(RenderSceneGIRadianceMode mode = RenderSceneGIRadianceMode::Reuse)
    {
        auto key = SurfaceKey(SurfaceMode::Disabled);
        key.sampling.radianceMode = mode;
        key.sceneRevision = 8;
        key.instances[0].position = {{303}, 36, 12};
        auto& inputs = key.radiance.emplace();
        inputs.tables = MakeRef<SceneGIStaticTables>();
        inputs.database = 7;
        inputs.world = 1;
        inputs.epoch = 2;
        inputs.cut = 3;
        inputs.seed = 2713;
        inputs.sky.mode = RenderSkyMode::Cubemap;
        inputs.sky.skyTexture = {10, 1};
        inputs.environment.prefilteredTexture = {11, 1};
        inputs.prefiltered = {{404}, 5, RHIFormat::RGBA16_FLOAT, RHISubresourceRange::Mip(0)};
        inputs.directional.emplace().value.lightId = 42;
        auto& point = inputs.locals.emplace_back().value;
        point.type = RenderLightType::Point;
        point.lightId = 43;
        auto& spot = inputs.locals.emplace_back().value;
        spot.type = RenderLightType::Spot;
        spot.lightId = 44;
        return key;
    }

    TEST(RayTracingSceneLifecycleValidation, RadianceUsesExactWorldLightsSkyAndPhysicalTableGeneration)
    {
        const auto original = RadianceKey();
        const auto check = [&](auto edit)
        {
            auto changed = original;
            edit(*changed.radiance);
            ASSERT_NE(changed, original);
            SceneGISurface::Timeline timeline;
            const auto before = timeline.Begin(SurfaceSignature(original), 10, 0);
            timeline.Presented(before, 10, true);
            ASSERT_TRUE(timeline.Publish(before, 10));
            const auto after = timeline.Begin(std::move(changed), 11, 10);
            EXPECT_NE(after, before);
            EXPECT_EQ(timeline.Readable(11), 0u);
            EXPECT_FALSE(timeline.Publish(before, 10));
        };
        check([](auto& w) { w.tables = MakeRef<SceneGIStaticTables>(); });
        check([](auto& w) { ++w.database; });
        check([](auto& w) { ++w.world; });
        check([](auto& w) { ++w.epoch; });
        check([](auto& w) { ++w.cut; });
        check([](auto& w) { ++w.seed; });
        check([](auto& w) { w.directional.reset(); });
        check([](auto& w) { w.directional->value.direction.x = 0.01f; });
        check([](auto& w) { w.directional->value.color.z = 0.5f; });
        check([](auto& w) { w.directional->value.castsShadows = true; });
        check([](auto& w) { w.locals.pop_back(); });
        check([](auto& w) { std::swap(w.locals[0], w.locals[1]); });
        check([](auto& w) { ++w.locals[0].value.lightId; });
        check([](auto& w) { w.locals[0].value.position.x = 0.125f; });
        check([](auto& w) { w.locals[0].value.normalizedIntensity = 0; });
        check([](auto& w) { w.locals[0].value.range = 18; });
        check([](auto& w) { w.locals[1].value.innerConeRadians = 0.25f; });
        check([](auto& w) { w.locals[1].value.outerConeRadians = 0.5f; });
        check([](auto& w) { w.sky.tint.y = 0.4f; });
        check([](auto& w) { w.sky.rotationRadians = 0.01f; });
        check([](auto& w) { ++w.sky.skyTexture.generation; });
        check([](auto& w) { ++w.background.revision; });
        check([](auto& w) { w.environment.intensity = 0; });
        check([](auto& w) { ++w.environment.prefilteredTexture.slot; });
        check([](auto& w) { ++w.prefiltered.instance.value; });
        check([](auto& w) { ++w.prefiltered.revision; });
        check([](auto& w) { ++w.prefiltered.range.baseMipLevel; });
        check([](auto& w) { w.prefiltered.format = RHIFormat::RGBA8_UNORM; });
    }

    TEST(RayTracingSceneLifecycleValidation, RadianceColdReceiptAndCameraMotionDoNotRequireFrameLocalIdentityReuse)
    {
        auto key = RadianceKey();
        RenderFrameIdentity frame{101, key.sceneRevision, key.surfaceGeneration, key.configurationRevision};
        RenderFrameHeaderV5 header;
        header.sequence = frame.frameSequence;
        header.requiredSceneRevision = frame.sceneRevision;
        header.surfaceGeneration = frame.surfaceGeneration;
        header.configurationRevision = frame.configurationRevision;
        header.outputWidth = key.extent.width;
        header.outputHeight = key.extent.height;
        header.temporalEpoch = key.radiance->epoch;
        header.worldRevision = key.radiance->world;
        header.deterministicSeed = key.radiance->seed;
        RenderViewSnapshot view;
        view.identity = key.view;
        view.cameraCutRevision = key.radiance->cut;
        RenderPresentedSceneReceipt receipt;
        receipt.databaseInstanceId = key.radiance->database;
        receipt.completedPresentedFrameSequence = frame.frameSequence;
        receipt.requiredSceneRevision = receipt.appliedSceneRevision = frame.sceneRevision;
        receipt.databaseTransition = RenderSceneDatabaseTransition::FullReset;
        receipt.realizationMode = RenderSceneRealizationMode::FullRebuild;
        receipt.canonicalMutationDigest = 10;
        const auto capture = [&]()
        {
            return SceneGISurface::Detail::CaptureWorld(key, header, receipt, view, frame, *key.radiance);
        };
        ASSERT_FALSE(receipt.available); // Staged until the exact frame presents.
        ASSERT_TRUE(capture());
        const auto first = key;
        SceneGISurface::Timeline timeline;
        const auto generation = timeline.Begin(SurfaceSignature(first), 101, 0);
        timeline.Presented(generation, 101, true);
        ASSERT_TRUE(timeline.Publish(generation, 101));
        ++header.sequence;
        ++header.simulationTick;
        ++frame.frameSequence;
        ++receipt.completedPresentedFrameSequence;
        ++receipt.canonicalMutationDigest;
        receipt.baseSceneRevision = frame.sceneRevision;
        receipt.databaseTransition = RenderSceneDatabaseTransition::None;
        receipt.realizationMode = RenderSceneRealizationMode::StaticReuse;
        view.absoluteTime = 1.0;
        ASSERT_TRUE(capture());
        EXPECT_EQ(key, first);
        EXPECT_EQ(timeline.Begin(SurfaceSignature(key), 102, 101), generation);
        EXPECT_EQ(timeline.Readable(102), 101u);
        ++receipt.completedPresentedFrameSequence;
        EXPECT_FALSE(capture());
        --receipt.completedPresentedFrameSequence;
        ++receipt.appliedSceneRevision;
        EXPECT_FALSE(capture());
        --receipt.appliedSceneRevision;
        ++header.requiredSceneRevision;
        EXPECT_FALSE(capture());
        --header.requiredSceneRevision;
        ++view.identity.cameraEntityPacked;
        EXPECT_FALSE(capture());
        --view.identity.cameraEntityPacked;
        header.worldRevision = 0;
        EXPECT_FALSE(capture());
    }

    TEST(RayTracingSceneLifecycleValidation, RadiancePublicationRequiresCompleteInputsAndNeverCrossesSurfaceModes)
    {
        using Mode = RenderSceneGICacheMode;
        for (const auto mode : {Mode::Source, Mode::Fill, Mode::Verify, Mode::Reuse})
        {
            auto key = RadianceKey(mode);
            SceneGISurface::Timeline timeline;
            const auto generation = timeline.Begin(SurfaceSignature(key), 15, 0);
            timeline.Presented(generation, 15, true);
            EXPECT_EQ(timeline.Publish(generation, 15), mode != Mode::Source);
            ASSERT_EQ(timeline.Begin(SurfaceSignature(key), 16, 15), generation);
            EXPECT_EQ(timeline.Readable(16), mode >= Mode::Verify ? 15u : 0u);
            timeline.Presented(generation, 16, true);
            const auto surface = timeline.Begin(SurfaceKey(mode), 17, 16);
            EXPECT_NE(surface, generation);
            EXPECT_EQ(timeline.Readable(17), 0u);
            EXPECT_FALSE(timeline.Publish(generation, 16));
            timeline.Presented(surface, 17, true);
            const auto returned = timeline.Begin(std::move(key), 18, 17);
            EXPECT_NE(returned, generation);
            EXPECT_NE(returned, surface);
            EXPECT_EQ(timeline.Readable(18), 0u);
        }
        for (uint32 fault = 0; fault < 3; ++fault)
        {
            auto key = RadianceKey();
            if (fault == 0) key.radiance.reset();
            if (fault == 1) key.radiance->tables.Reset();
            if (fault == 2) key.sampling.surfaceMode = Mode::Reuse;
            SceneGISurface::Timeline timeline;
            const auto generation = timeline.Begin(std::move(key), 1, 0);
            timeline.Presented(generation, 1, true);
            EXPECT_FALSE(timeline.Publish(generation, 1));
        }
    }

    TEST_F(SceneGIMaterialValidation, RadianceBindsPhysicalPositionAndExactEnvironmentResource)
    {
        ScreenInputs input;
        ASSERT_NO_FATAL_FAILURE(PrepareScreen(input));
        auto& context = input.context;
        context.featureFrameIdentity = {10, 11, 12, 13};
        context.featureViewIdentity = {5, 6, 0, ViewRole::Main};
        context.view.viewportWidth = 2560;
        context.view.viewportHeight = 1440;
        context.sceneGISampling.gatherProbes = true;
        context.sceneGISampling.radianceMode = RenderSceneGIRadianceMode::Verify;
        const auto streams = registry.ResolveMeshBuffers(input.topology.records[0].mesh);
        ASSERT_TRUE(streams.IsValid() && streams.uvBuffer);
        std::array indices{streams.indexBuffer};
        std::array uvs{streams.uvBuffer};
        SurfaceSignature first, next;
        const auto capture = [&](SurfaceSignature& output)
        {
            return SceneGISurface::Detail::Capture(context, registry, input.topology, materials, geometry,
                                                   indices, uvs, output, error);
        };
        ASSERT_TRUE(capture(first)) << error;
        EXPECT_FALSE(first.radiance);
        EXPECT_EQ(first.instances.at(0).position.instance, streams.positionBuffer->GetResourceInstanceId());
        context.view.cameraPosition.x += 5;
        context.view.currentTemporalJitter.pixelOffset.x = 0.25f;
        ++context.featureFrameIdentity.frameSequence;
        ++context.view.exposureStateContentHash;
        ASSERT_TRUE(capture(next)) << error;
        EXPECT_EQ(first, next);
        ++next.instances[0].position.instance.value;
        EXPECT_NE(first, next);
        EXPECT_FALSE(SceneGISurface::AttachRadianceInputs(first, context, {}, error));
        EXPECT_FALSE(first.radiance);
        context.sceneGISampling.surfaceMode = SurfaceMode::Verify;
        EXPECT_FALSE(capture(next));

        class View final : public RHITextureView
        {
        public:
            explicit View(RHITextureRef texture) : RHITextureView(std::move(texture)) {}
            RHIFormat GetFormat() const override { return GetTexture()->GetFormat(); }
            const RHISubresourceRange& GetSubresourceRange() const override { return range; }
            RHISubresourceRange range = RHISubresourceRange::Mip(0);
        };
        const RenderResourceHandle h{10, 1};
        ASSERT_NO_FATAL_FAILURE(Texture(h));
        const auto* texture = registry.ResolveTexture(h);
        ASSERT_NE(texture, nullptr);
        View current(texture->texture), other(RHITextureRef(new SceneGITexture(RHIFormat::RGBA8_UNORM)));
        SceneGISurface::WorldTexture a, b;
        ASSERT_TRUE(SceneGISurface::Detail::CaptureTexture(registry, h, &current, a));
        EXPECT_EQ(a.revision, registry.GetContentRevision(h));
        EXPECT_EQ(a.instance, texture->texture->GetResourceInstanceId());
        ASSERT_TRUE(SceneGISurface::Detail::CaptureTexture(registry, h, &current, b));
        EXPECT_EQ(a, b);
        current.range = RHISubresourceRange::All();
        ASSERT_TRUE(SceneGISurface::Detail::CaptureTexture(registry, h, &current, b));
        EXPECT_NE(a, b);
        EXPECT_FALSE(SceneGISurface::Detail::CaptureTexture(registry, h, &other, b));
        EXPECT_FALSE(SceneGISurface::Detail::CaptureTexture(registry, {10, 2}, &current, b));
    }

    TEST(RayTracingSceneLifecycleValidation, SurfaceTimelineRequiresPresentationAndMonotonicCompletedFrames)
    {
        SceneGISurface::Timeline timeline;
        const auto generation = timeline.Begin(SurfaceKey(), 101, 0);
        ASSERT_NE(generation, 0u);
        EXPECT_EQ(timeline.Readable(101), 0u);
        EXPECT_FALSE(timeline.Publish(generation, 101)); // Still recording.
        timeline.Presented(generation + 1, 101, true);
        timeline.Presented(generation, 102, true);
        EXPECT_FALSE(timeline.Publish(generation, 101));
        timeline.Presented(generation, 101, true);
        EXPECT_FALSE(timeline.Publish(generation, 100)); // Predates this generation.
        EXPECT_FALSE(timeline.Publish(generation, 102));
        EXPECT_FALSE(timeline.Publish(generation + 1, 101));
        ASSERT_TRUE(timeline.Publish(generation, 101));
        EXPECT_FALSE(timeline.Publish(generation, 101));
        EXPECT_EQ(timeline.Readable(101), 0u);
        for (uint64 n = 102; n <= 110; ++n)
        {
            ASSERT_EQ(timeline.Begin(SurfaceKey(), n, n - 1), generation);
            EXPECT_EQ(timeline.Readable(n), n <= 109 ? 101u : 0u);
            EXPECT_FALSE(timeline.Publish(generation, n));
            timeline.Presented(generation, n, true);
        }
        // Newer draws are queued. Completion of an earlier presented frame
        // can still supply a source until a more recent candidate wins.
        ASSERT_EQ(timeline.Begin(SurfaceKey(), 111, 110), generation);
        EXPECT_FALSE(timeline.Publish(generation, 102));
        ASSERT_TRUE(timeline.Publish(generation, 103));
        EXPECT_EQ(timeline.Readable(111), 103u);
        ASSERT_TRUE(timeline.Publish(generation, 109));
        EXPECT_FALSE(timeline.Publish(generation, 108));
        EXPECT_EQ(timeline.Readable(111), 109u);
        EXPECT_EQ(timeline.Readable(110), 0u);
        timeline.Presented(generation, 111, false);
        EXPECT_EQ(timeline.Readable(112), 0u);
        EXPECT_FALSE(timeline.Publish(generation, 110));
        timeline.Presented(generation, 111, true);
        EXPECT_FALSE(timeline.Publish(generation, 111));
        const auto next = timeline.Begin(SurfaceKey(), 112, 111);
        EXPECT_NE(next, generation);
        timeline.Presented(generation, 112, true);
        EXPECT_FALSE(timeline.Publish(next, 112));
        timeline.Presented(next, 112, true);
        ASSERT_TRUE(timeline.Publish(next, 112));
        timeline.Invalidate(); // Failed GPU validation must revoke outstanding candidates.
        EXPECT_FALSE(timeline.Publish(next, 112));
        EXPECT_EQ(timeline.Readable(113), 0u);
        EXPECT_NE(timeline.Begin(SurfaceKey(), 113, 112), next);
    }

    TEST(RayTracingSceneLifecycleValidation, SurfaceTimelineBreaksOnDiscontinuityModeAndUnresolvedPresentation)
    {
        SceneGISurface::Timeline timeline;
        uint64 old = 0;
        const auto cold = [&](uint64 frame, uint64 prior, SurfaceMode mode)
        {
            const auto generation = timeline.Begin(SurfaceKey(mode), frame, prior);
            EXPECT_NE(generation, 0u);
            EXPECT_NE(generation, old);
            EXPECT_EQ(timeline.Readable(frame), 0u);
            timeline.Presented(generation, frame, true);
            EXPECT_FALSE(timeline.Publish(old, frame));
            EXPECT_EQ(timeline.Publish(generation, frame), mode != SurfaceMode::Source);
            old = generation;
        };
        cold(1, 0, SurfaceMode::Reuse);
        cold(2, 0, SurfaceMode::Reuse);
        cold(4, 2, SurfaceMode::Reuse);
        cold(5, 3, SurfaceMode::Reuse);
        cold(6, 5, SurfaceMode::Fill);
        ASSERT_EQ(timeline.Begin(SurfaceKey(SurfaceMode::Fill), 7, 6), old);
        EXPECT_EQ(timeline.Readable(7), 0u);
        timeline.Presented(old, 7, true);
        cold(8, 7, SurfaceMode::Verify);
        ASSERT_EQ(timeline.Begin(SurfaceKey(SurfaceMode::Verify), 9, 8), old);
        EXPECT_EQ(timeline.Readable(9), 8u);
        cold(10, 9, SurfaceMode::Verify); // No presentation decision for 9.
        cold(11, 10, SurfaceMode::Source);
        cold(12, 11, SurfaceMode::Reuse);
        cold(12, 11, SurfaceMode::Reuse); // Re-recording a sequence also changes generation.
        cold(1, 12, SurfaceMode::Reuse);
    }

    TEST(RayTracingSceneLifecycleValidation, SurfaceGenerationUsesExactRecordsEvenUnderStructuralHashCollision)
    {
        const auto original = SurfaceKey();
        const auto check = [&](const auto& change)
        {
            auto changed = original;
            change(changed);
            ASSERT_EQ(original.topology.hash, changed.topology.hash);
            EXPECT_NE(original, changed);
            SceneGISurface::Timeline timeline;
            const auto before = timeline.Begin(SurfaceSignature(original), 10, 0);
            timeline.Presented(before, 10, true);
            ASSERT_TRUE(timeline.Publish(before, 10));
            const auto after = timeline.Begin(std::move(changed), 11, 10);
            EXPECT_NE(before, after);
            EXPECT_EQ(timeline.Readable(11), 0u);
            EXPECT_FALSE(timeline.Publish(before, 10));
            timeline.Presented(after, 11, true);
            EXPECT_NE(timeline.Begin(SurfaceSignature(original), 12, 11), before);
            EXPECT_FALSE(timeline.Publish(after, 11));
        };
        check([](auto& s) { ++s.topology.records[0].entityId; });
        check([](auto& s) { ++s.topology.records[0].materialContentRevision; });
        check([](auto& s) { ++s.topology.records[0].meshContentRevision; });
        check([](auto& s) { ++s.topology.records[0].mesh.generation; });
        check([](auto& s) { ++s.topology.records[0].submeshIndex; });
        check([](auto& s) { ++s.topology.records[0].baseColorUVSet; });
        check([](auto& s) { ++s.resourceRevision; });
        check([](auto& s) { ++s.indices[0].instance.value; });
        check([](auto& s) { ++s.uvs[0].instance.value; });
        check([](auto& s) { ++s.uvs[0].bytes; });
        check([](auto& s) { ++s.indices[0].stride; });
        check([](auto& s) { ++s.instances[0].indexCount; });
        check([](auto& s) { ++s.instances[0].world[12]; });
        check([](auto& s) { ++s.instances[0].material[0]; });
        check([](auto& s) { ++s.instances[0].geometry[7]; });
        check([](auto& s) { ++s.view.cameraEntityPacked; });
        check([](auto& s) { ++s.view.sceneRuntimeId; });
        check([](auto& s) { ++s.extent.width; });
        check([](auto& s) { ++s.surfaceGeneration; });
        check([](auto& s) { ++s.configurationRevision; });
        check([](auto& s) { s.sampling.opacityOnly = true; });
    }

    TEST(RayTracingSceneLifecycleValidation, SurfacePublicationRejectsInvalidModesAndKeepsFullSequenceWidth)
    {
        SceneGISurface::Timeline timeline;
        for (const auto mode : {SurfaceMode::Disabled, static_cast<SurfaceMode>(255)})
        {
            const auto generation = timeline.Begin(SurfaceKey(mode), 1, 0);
            timeline.Presented(generation, 1, true);
            EXPECT_FALSE(timeline.Publish(generation, 1));
            EXPECT_EQ(timeline.Readable(2), 0u);
        }
        constexpr uint64 frame = (uint64{1} << 32u) + 19u;
        const auto generation = timeline.Begin(SurfaceKey(), frame, 0);
        timeline.Presented(generation, frame, true);
        EXPECT_FALSE(timeline.Publish(generation, 19));
        EXPECT_FALSE(timeline.Publish(0, frame));
        EXPECT_FALSE(timeline.Publish(generation, 0));
        ASSERT_TRUE(timeline.Publish(generation, frame));
        EXPECT_EQ(timeline.Begin(SurfaceKey(), frame + 1, frame), generation);
        EXPECT_EQ(timeline.Readable(frame + 1), frame);
        timeline.Invalidate();
        timeline.Presented(generation, frame + 1, true);
        EXPECT_FALSE(timeline.Publish(generation, frame + 1));
        EXPECT_EQ(timeline.Readable(frame + 2), 0u);
    }

    TEST_F(SceneGIMaterialValidation, SurfaceSignatureBindsOffscreenTransformsAndCommittedPhysicalStreams)
    {
        ScreenInputs input;
        ASSERT_NO_FATAL_FAILURE(PrepareScreen(input));
        input.AddReceiver(88);
        input.opaque.pop_back(); // Still a TLAS instance, absent from raster visibility.
        auto second = input.topology.records[0];
        second.entityId = 88;
        input.topology.records.push_back(second);
        ++input.topology.instanceCount;
        materials.push_back(materials.front());
        geometry.push_back(geometry.front());
        auto& context = input.context;
        context.featureFrameIdentity = {10, 11, 12, 13};
        context.featureViewIdentity = {5, 6, 0, ViewRole::Main};
        context.view.viewportWidth = 2560;
        context.view.viewportHeight = 1440;
        context.sceneGISampling.gatherProbes = true;
        context.sceneGISampling.surfaceMode = SurfaceMode::Verify;
        const auto streams = registry.ResolveMeshBuffers(second.mesh);
        ASSERT_TRUE(streams.IsValid());
        ASSERT_TRUE(streams.uvBuffer && streams.uv1Buffer);
        std::array indices{streams.indexBuffer};
        std::array uvs{streams.uvBuffer, streams.uv1Buffer};
        const auto capture = [&](SurfaceSignature& result)
        {
            return SceneGISurface::Detail::Capture(context, registry, input.topology, materials, geometry,
                                                    indices, uvs, result, error);
        };
        SurfaceSignature first, next;
        ASSERT_TRUE(capture(first)) << error;
        ASSERT_EQ(first.instances.size(), 2u);
        EXPECT_EQ(first.instances[1].indexCount, 3u);
        EXPECT_EQ(first.indices.at(0).instance, streams.indexBuffer->GetResourceInstanceId());
        EXPECT_EQ(first.uvs.at(0).instance, streams.uvBuffer->GetResourceInstanceId());
        ++context.featureFrameIdentity.frameSequence;
        ++context.featureFrameIdentity.sceneRevision;
        ASSERT_TRUE(capture(next)) << error;
        EXPECT_NE(first, next);
        --context.featureFrameIdentity.sceneRevision;
        context.view.currentTemporalJitter.pixelOffset.x = 0.25f;
        ASSERT_TRUE(capture(next)) << error;
        EXPECT_EQ(first, next);
        auto& object = input.scene.GetMutableObject(1);
        object.worldMatrix[3][1] = 1.5f;
        ASSERT_TRUE(capture(next)) << error;
        EXPECT_NE(first, next);
        object.worldMatrix = Mat4Identity();
        // A transform restored after one or more moving frames has the same
        // local surface key but is not allowed to resurrect the old generation.
        SceneGISurface::Timeline timeline;
        const auto stationary = timeline.Begin(SurfaceSignature(first), 10, 0);
        timeline.Presented(stationary, 10, true);
        ASSERT_TRUE(timeline.Publish(stationary, 10));
        const auto moving = timeline.Begin(std::move(next), 11, 10);
        EXPECT_NE(moving, stationary);
        EXPECT_EQ(timeline.Readable(11), 0u);
        timeline.Presented(moving, 11, true);
        ASSERT_TRUE(capture(next)) << error;
        EXPECT_EQ(next, first);
        const auto restored = timeline.Begin(std::move(next), 12, 11);
        EXPECT_NE(restored, stationary);
        EXPECT_NE(restored, moving);
        EXPECT_FALSE(timeline.Publish(moving, 11));
        EXPECT_EQ(timeline.Readable(12), 0u);
        std::swap(input.topology.records[0], input.topology.records[1]);
        ASSERT_TRUE(capture(next)) << error;
        EXPECT_NE(first, next);
        std::swap(input.topology.records[0], input.topology.records[1]);
        input.topology.records[1].baseColorUVSet = geometry[1].baseColorUVSet = geometry[1].uvBufferTableIndex = 1;
        ASSERT_TRUE(capture(next)) << error;
        EXPECT_NE(first, next);
        input.topology.records[1].baseColorUVSet = geometry[1].baseColorUVSet = geometry[1].uvBufferTableIndex = 0;
        RHIBufferRef replacement(new SceneGIStream(8));
        uvs[1] = replacement.Get(); // Even an unreferenced physical table row participates.
        ASSERT_TRUE(capture(next)) << error;
        EXPECT_NE(first, next);
        uvs[1] = streams.uv1Buffer;
        ASSERT_TRUE(capture(next)) << error;
        EXPECT_EQ(first, next);
        const auto reject = [&]()
        {
            EXPECT_FALSE(capture(next));
            EXPECT_FALSE(error.empty());
            EXPECT_EQ(next, first); // Failed captures never publish a partial key.
        };
        uvs[0] = replacement.Get();
        reject();
        uvs[0] = streams.uvBuffer;
        RHIBufferRef otherIndex(new SceneGIStream(4));
        indices[0] = otherIndex.Get();
        reject();
        indices[0] = streams.indexBuffer;
        ++geometry[1].indexElementOffset;
        reject();
        --geometry[1].indexElementOffset;
        ++geometry[1].baseVertex;
        reject();
        --geometry[1].baseVertex;
        geometry[1].uvBufferTableIndex = RVX_INVALID_INDEX;
        reject();
        geometry[1].uvBufferTableIndex = 0;
        ++input.topology.records[1].materialContentRevision;
        reject();
        --input.topology.records[1].materialContentRevision;
        ++object.meshContentRevision;
        reject();
        --object.meshContentRevision;
        object.worldMatrix[1][1] = std::numeric_limits<float>::infinity();
        reject();
        object.worldMatrix = Mat4Identity();
        context.sceneGISampling.surfaceMode = SurfaceMode::Disabled;
        reject();
        context.sceneGISampling.surfaceMode = SurfaceMode::Verify;
        ASSERT_NO_FATAL_FAILURE(Publish({10, 1}, {}));
        ASSERT_TRUE(capture(next)) << error;
        EXPECT_NE(first, next);
    }

    TEST_F(SceneGIMaterialValidation, ScreenSlotUsesPhysicalIndexAndRejectsMotionInEitherInstance)
    {
        ScreenInputs input;
        ASSERT_NO_FATAL_FAILURE(PrepareScreen(input));
        input.AddReceiver(2);
        auto second = input.topology.records.front();
        second.entityId = 2;
        second.materialFlags |= static_cast<uint32>(Flag::DisableShadowReception);
        input.topology.records.push_back(second);
        ++input.topology.instanceCount;
        materials.push_back(materials.front());
        materials.back().flags = second.materialFlags;
        geometry.push_back(geometry.front());
        records.push_back(records.front());
        ASSERT_TRUE(BuildScreen(input)) << error;
        ASSERT_EQ(input.slots.size(), 4u);
        EXPECT_EQ(input.slots[0].materialRow, 0x53434e32u);
        EXPECT_EQ(input.slots[0].slot, 1u);
        EXPECT_EQ(input.slots[0].generation, 0u);
        EXPECT_EQ(input.slots[0].eligible, 4u);
        EXPECT_EQ(input.slots[1].materialRow, RVX_INVALID_INDEX);
        EXPECT_EQ(input.slots[3].materialRow, 0u);
        EXPECT_EQ(input.slots[3].slot, 3u);
        EXPECT_EQ(input.slots[3].generation, 1u);
        EXPECT_EQ(input.slots[3].eligible, 1u);
        for (size_t i = 0; i < 2; ++i)
        {
            auto& object = input.scene.GetMutableObject(i);
            object.previousWorldMatrix[3][0] = 0.1f;
            ASSERT_TRUE(BuildScreen(input)) << error;
            EXPECT_EQ(input.slots[0].slot, 0u);
            EXPECT_EQ(input.slots[3].eligible, 0u);
            object.previousWorldMatrix = object.worldMatrix;
        }
        input.scene.GetMutableObject(0).previousWorldMatrixValid = 0;
        ASSERT_TRUE(BuildScreen(input)) << error;
        EXPECT_EQ(input.slots[3].eligible, 0u);
    }

    TEST_F(SceneGIMaterialValidation, ScreenSlotRequiresEveryRasterDrawToMatchAnEligibleSurface)
    {
        ScreenInputs input;
        ASSERT_NO_FATAL_FAILURE(PrepareScreen(input));
        ASSERT_TRUE(BuildScreen(input)) << error;
        ASSERT_EQ(input.slots[3].eligible, 1u);
        input.AddReceiver(77); // Same slot on a skinned object omitted by TLAS construction.
        input.scene.GetMutableObject(1).hasSkinningPaletteProvider = true;
        ASSERT_TRUE(BuildScreen(input)) << error;
        EXPECT_EQ(input.slots[3].eligible, 0u);
        input.opaque.pop_back();
        auto& key = input.opaque.front().packet.pipelineKey;
        key.cullMode = MaterialCullMode::NoCull;
        ASSERT_TRUE(BuildScreen(input)) << error;
        EXPECT_EQ(input.slots[3].eligible, 0u);
        key.cullMode = MaterialCullMode::Back;
        input.masked = input.opaque;
        ASSERT_TRUE(BuildScreen(input)) << error;
        EXPECT_EQ(input.slots[3].eligible, 0u);
        input.masked.clear();
        input.context.view.currentWind.w = 1.0f;
        ASSERT_TRUE(BuildScreen(input)) << error;
        EXPECT_EQ(input.slots[3].eligible, 0u);
        input.context.view.currentWind.w = 0.0f;
        input.opaque.clear();
        ASSERT_TRUE(BuildScreen(input)) << error;
        EXPECT_EQ(input.slots[0].slot, 0u);
    }

    TEST_F(SceneGIMaterialValidation, ScreenSlotDistinguishesOrdinaryMapsFromExtraLayers)
    {
        ScreenInputs input;
        ASSERT_NO_FATAL_FAILURE(PrepareScreen(input));
        auto& m = materials.front();
        auto& r = input.topology.records.front();
        m.sourceTextureFlags = records[0].sourceFlags = 31u;
        m.flags |= static_cast<uint32>(Flag::HasBaseColorTexture | Flag::HasNormalTexture |
                                       Flag::HasMetallicRoughnessTexture | Flag::HasEmissiveTexture);
        r.materialFlags = m.flags;
        ASSERT_TRUE(BuildScreen(input)) << error;
        EXPECT_EQ(input.slots[3].eligible, 1u);
        m.clearcoatAndTransmission.x = 0.1f;
        ASSERT_TRUE(BuildScreen(input)) << error;
        EXPECT_EQ(input.slots[3].eligible, 0u);
        m.clearcoatAndTransmission.x = 0.0f;
        records[0].transport.header[1] = RVX_MATERIAL_TRANSPORT_ANISOTROPY;
        ASSERT_TRUE(BuildScreen(input)) << error;
        EXPECT_EQ(input.slots[3].eligible, 0u);
        records[0].transport.header[1] = 0;
        m.flags |= static_cast<uint32>(Flag::DoubleSided);
        r.materialFlags = m.flags;
        ASSERT_TRUE(BuildScreen(input)) << error;
        EXPECT_EQ(input.slots[3].eligible, 0u);
    }

    TEST_F(SceneGIMaterialValidation, ScreenSlotRejectsGroundThatMixesItsMaps)
    {
        ScreenInputs input;
        ASSERT_NO_FATAL_FAILURE(PrepareScreen(input, -16384.0f));
        ASSERT_TRUE(BuildScreen(input)) << error;
        EXPECT_EQ(input.slots[3].eligible, 1u);
        auto& m = materials.front();
        m.sourceTextureFlags = records[0].sourceFlags = 31u;
        m.flags |= static_cast<uint32>(Flag::HasBaseColorTexture | Flag::HasNormalTexture |
                                       Flag::HasMetallicRoughnessTexture | Flag::HasEmissiveTexture);
        input.topology.records.front().materialFlags = m.flags;
        ASSERT_TRUE(BuildScreen(input)) << error;
        EXPECT_EQ(input.slots[3].eligible, 0u);
    }

    TEST_F(SceneGIMaterialValidation, ScreenSlotBlocksVisibleAndOffscreenInterfacesBeyondRasterTable)
    {
        ScreenInputs input;
        ASSERT_NO_FATAL_FAILURE(PrepareScreen(input));
        input.transparent.push_back(input.opaque.front());
        ASSERT_TRUE(BuildScreen(input)) << error;
        EXPECT_EQ(input.slots[0].generation, 1u);
        EXPECT_EQ(input.slots[0].slot, 0u);
        EXPECT_EQ(input.slots[3].eligible, 0u);
        input.transparent.clear();
        const RenderResourceHandle distant{9, 1};
        ASSERT_NO_FATAL_FAILURE(Publish(distant, {}));
        input.AddReceiver(9);
        input.opaque.pop_back();
        input.scene.GetMutableObject(1).material = distant;
        auto row = input.topology.records.front();
        row.entityId = 9;
        row.materialId = Pack(distant);
        row.materialContentRevision = registry.GetContentRevision(distant);
        input.topology.records.push_back(row);
        ++input.topology.instanceCount;
        materials.push_back(Base(distant));
        materials.back().flags = row.materialFlags;
        geometry.push_back(geometry.front());
        records.push_back(records.front());
        ASSERT_TRUE(BuildScreen(input)) << error;
        EXPECT_EQ(input.slots[3].eligible, 1u);
        materials.back().clearcoatAndTransmission.w = 0.5f;
        ASSERT_TRUE(BuildScreen(input)) << error;
        EXPECT_EQ(input.slots[0].generation, 1u);
        EXPECT_EQ(input.slots[0].slot, 0u);
        EXPECT_EQ(input.slots[3].eligible, 0u);
    }

    TEST_F(SceneGIMaterialValidation, ScreenInterfaceBoundsUseUploadedPositionsAndDeduplicateVisibleDraws)
    {
        ScreenInputs input;
        ASSERT_NO_FATAL_FAILURE(PrepareScreen(input));
        ASSERT_NO_FATAL_FAILURE(PublishInterfaceMesh({2, 1}));
        auto object = InterfaceObject(42);
        object.worldMatrix[0] = Vec4(0, -2, 0, 0);
        object.worldMatrix[1] = Vec4(-3, 0, 0, 0);
        object.worldMatrix[3] = Vec4(10, -4, 7, 1);
        object.previousWorldMatrix = object.worldMatrix;
        MeshBatch batch;
        batch.mesh = object.mesh;
        batch.material = object.material;
        batch.objectId = object.entityId;
        batch.materialMode = MaterialRenderMode::Transparent;
        object.meshBatches.push_back(batch);
        input.scene.AddObject(object);
        RenderDrawItem draw;
        draw.objectIndex = 1;
        draw.packet.objectId = object.entityId;
        draw.mesh = draw.packet.geometryKey.mesh = object.mesh;
        draw.material = draw.packet.materialKey.material = object.material;
        draw.renderMode = MaterialRenderMode::Transparent;
        input.transparent = {draw, draw};
        const auto check = [&]()
        {
            ASSERT_TRUE(BuildScreen(input)) << error;
            ASSERT_EQ(input.slots.size(), 6u);
            EXPECT_EQ(input.slots[0].materialRow, 0x53434e32u);
            EXPECT_EQ(input.slots[0].slot, 1u);
            EXPECT_EQ(input.slots[0].generation, 0u);
            EXPECT_EQ(input.slots[0].eligible, 4u);
            EXPECT_EQ(input.slots[3].eligible, 1u);
            EXPECT_EQ(input.slots[4].eligible, 0u);
            EXPECT_EQ(input.slots[5].eligible, 0u);
            const auto lo = UnpackBound(input.slots[4]);
            const auto hi = UnpackBound(input.slots[5]);
            const Vec3 expectedMin(-2, -8, 7), expectedMax(16, -2, 7);
            for (int axis = 0; axis < 3; ++axis)
            {
                EXPECT_LT(lo[axis], expectedMin[axis]);
                EXPECT_GT(hi[axis], expectedMax[axis]);
                EXPECT_NEAR(lo[axis], expectedMin[axis], 0.01f);
                EXPECT_NEAR(hi[axis], expectedMax[axis], 0.01f);
            }
        };
        check();
        auto& retained = input.scene.GetMutableObject(1);
        retained.materialModes.clear();
        input.transparent.clear();
        check(); // Retained batch only, omitted from both visibility and TLAS.
        retained.meshBatches.clear();
        input.transparent = {draw};
        check(); // Independent visible list only.
        auto& marked = input.transparent.front();
        marked.material = marked.packet.materialKey.material = input.opaque.front().material;
        ASSERT_TRUE(BuildScreen(input)) << error;
        ASSERT_EQ(input.slots.size(), 6u);
        EXPECT_EQ(input.slots[0].slot, 0u);
        EXPECT_EQ(input.slots[3].eligible, 0u); // Shared transparent slots must never become proposals.
        marked = draw;
        input.transparent.front().packet.pipelineKey.skinned = true;
        ExpectScreenBlocked(input);
        input.transparent.front() = draw;
        input.transparent.front().objectIndex = RVX_INVALID_INDEX;
        ExpectScreenBlocked(input);
    }

    TEST_F(SceneGIMaterialValidation, ScreenInterfaceBoundsIncludeTLASOnlyGlassBeyondTheRasterTable)
    {
        ScreenInputs input;
        ASSERT_NO_FATAL_FAILURE(PrepareScreen(input));
        ASSERT_NO_FATAL_FAILURE(PublishInterfaceMesh({2, 1}));
        auto glass = InterfaceObject(9);
        glass.materialModes.clear();
        ASSERT_NO_FATAL_FAILURE(Publish(glass.material, {}));
        input.scene.AddObject(glass);
        auto row = input.topology.records.front();
        row.entityId = glass.entityId;
        row.mesh = glass.mesh;
        row.meshContentRevision = glass.meshContentRevision;
        row.materialId = Pack(glass.material);
        row.materialContentRevision = registry.GetContentRevision(glass.material);
        input.topology.records.push_back(row);
        ++input.topology.instanceCount;
        materials.push_back(Base(glass.material));
        materials.back().flags = row.materialFlags;
        materials.back().clearcoatAndTransmission.w = 0.5f;
        geometry.push_back(geometry.front());
        records.push_back(records.front());
        ASSERT_TRUE(BuildScreen(input)) << error;
        ASSERT_EQ(input.slots.size(), 6u);
        EXPECT_EQ(input.slots[0].generation, 0u);
        EXPECT_EQ(input.slots[3].eligible, 1u);
        EXPECT_LT(UnpackBound(input.slots[4]).x, -1);
        EXPECT_GT(UnpackBound(input.slots[5]).x, 2);
        input.topology.records.back().geometryClassification = RayTracingGeometryClassification::SkinnedUnsupported;
        ExpectScreenBlocked(input);
    }

    TEST_F(SceneGIMaterialValidation, ScreenInterfaceUnknownOrMovingGeometryDiscardsAllBoxes)
    {
        ScreenInputs input;
        ASSERT_NO_FATAL_FAILURE(PrepareScreen(input));
        ASSERT_NO_FATAL_FAILURE(PublishInterfaceMesh({2, 1}));
        ASSERT_NO_FATAL_FAILURE(PublishInterfaceMesh({4, 1}, false));
        ASSERT_NO_FATAL_FAILURE(PublishInterfaceMesh({5, 1}, true, false));
        input.scene.AddObject(InterfaceObject(42));
        input.scene.AddObject(InterfaceObject(43));
        ASSERT_TRUE(BuildScreen(input)) << error;
        ASSERT_EQ(input.slots.size(), 8u);
        auto& object = input.scene.GetMutableObject(2);
        for (const uint32 slot : {1u, 4u, 5u, 6u})
        {
            object = InterfaceObject(43, {slot, 1});
            ExpectScreenBlocked(input); // Missing measurement, stream, finite positions, or mesh.
        }
        object = InterfaceObject(43);
        ++object.meshContentRevision;
        ExpectScreenBlocked(input);
        object = InterfaceObject(43);
        object.hasSkinningPaletteProvider = true;
        ExpectScreenBlocked(input);
        object = InterfaceObject(43);
        object.previousWorldMatrixValid = 0;
        ExpectScreenBlocked(input);
        object = InterfaceObject(43);
        object.previousWorldMatrix[3][0] = 0.01f;
        ExpectScreenBlocked(input);
        for (const auto value : {std::numeric_limits<float>::infinity(), (std::numeric_limits<float>::max)()})
        {
            object = InterfaceObject(43);
            object.previousWorldMatrix[0][0] = object.worldMatrix[0][0] = value;
            ExpectScreenBlocked(input);
        }
        object = InterfaceObject(43);
        object.previousWorldMatrix[0][3] = object.worldMatrix[0][3] = 0.5f;
        ExpectScreenBlocked(input);
        object = InterfaceObject(43);
        input.context.transparentDrawItems = nullptr;
        ExpectScreenBlocked(input);
    }

    TEST_F(SceneGIMaterialValidation, ScreenInterfaceOverflowKeepsEveryOffscreenInstanceCovered)
    {
        ScreenInputs input;
        ASSERT_NO_FATAL_FAILURE(PrepareScreen(input));
        ASSERT_NO_FATAL_FAILURE(PublishInterfaceMesh({2, 1}));
        for (uint32 i = 0; i < 259; ++i)
        {
            auto glass = InterfaceObject(100 + i);
            glass.previousWorldMatrix[3][0] = glass.worldMatrix[3][0] = 10.0f * i;
            input.scene.AddObject(glass);
        }
        ASSERT_TRUE(BuildScreen(input)) << error;
        ASSERT_EQ(input.slots.size(), 4u + 2u * 256u);
        EXPECT_EQ(input.slots[0].generation, 0u);
        EXPECT_EQ(input.slots[3].eligible, 1u);
        for (uint32 i = 0; i < 259; ++i)
        {
            bool covered = false;
            for (size_t j = 4; j < input.slots.size(); j += 2)
                covered |= UnpackBound(input.slots[j]).x <= 10.0f * i - 1 &&
                           UnpackBound(input.slots[j + 1]).x >= 10.0f * i + 2;
            EXPECT_TRUE(covered) << i;
        }
        EXPECT_FALSE(BuildScreen(input, RVX_INVALID_INDEX));
        EXPECT_EQ(input.slots.size(), 4u + 2u * 256u);
    }

    TEST_F(SceneGIMaterialValidation, ScreenSlotIdentityFailuresDoNotPublishPartialTables)
    {
        ScreenInputs input;
        ASSERT_NO_FATAL_FAILURE(PrepareScreen(input));
        ASSERT_TRUE(BuildScreen(input)) << error;
        const auto reject = [&]()
        {
            EXPECT_FALSE(BuildScreen(input));
            EXPECT_FALSE(error.empty());
            ASSERT_EQ(input.slots.size(), 4u);
            EXPECT_EQ(input.slots[0].slot, 1u);
            EXPECT_EQ(input.slots[3].eligible, 1u);
        };
        ++input.topology.records.front().meshContentRevision;
        reject();
        --input.topology.records.front().meshContentRevision;
        ++materials.front().materialIdLow;
        reject();
        --materials.front().materialIdLow;
        ++input.opaque.front().packet.objectId;
        reject();
        --input.opaque.front().packet.objectId;
        records.clear();
        reject();
    }

    TEST_F(SceneGIMaterialValidation, PagedMeshKeepsL0ForSharedOffscreenAndMovingRayInstances)
    {
        const RenderResourceHandle mesh{1, 1}, nearMaterial{2, 1}, farMaterial{3, 1};
        PagedStreams streams;
        ASSERT_NO_FATAL_FAILURE(PublishPagedMesh(mesh, 11, streams));
        ASSERT_NO_FATAL_FAILURE(Publish(nearMaterial, {}));
        MaterialUploadPayload blue;
        blue.sourceData.baseColorFactor = Vec4{0.25f, 0.5f, 1.0f, 1.0f};
        ASSERT_NO_FATAL_FAILURE(Publish(farMaterial, blue));

        RenderScene scene;
        RenderObject object;
        object.entityId = 41;
        object.drawable = true;
        object.mesh = mesh;
        object.meshContentRevision = registry.GetContentRevision(mesh);
        object.material = nearMaterial;
        object.materialModes = {RenderMaterialMode::Opaque};
        scene.AddObject(object);
        object.entityId = 42;
        object.material = farMaterial;
        object.worldMatrix[3][0] = 150.0f;
        scene.AddObject(object);

        // Explicit candidate sets model the two callers. The second object
        // is absent from the raster list, not hidden from the world.
        const std::array<uint32, 1> visible{0};
        const std::array<uint32, 2> all{0, 1};
        const auto rasterOnly = BuildRayTracingSceneBuildPlan(scene, visible, registry);
        ASSERT_EQ(rasterOnly.instances.size(), 1u);
        ASSERT_NO_FATAL_FAILURE(CheckPagedL0(rasterOnly, mesh, streams));
        RayTracingSceneOptions options;
        options.includeTransparent = true;
        const auto plan = [&]() { return BuildRayTracingSceneBuildPlan(scene, all, registry, options); };
        const auto first = plan();
        ASSERT_EQ(first.instances.size(), 2u);
        ASSERT_TRUE(first.skips.empty());
        ASSERT_NO_FATAL_FAILURE(CheckPagedL0(first, mesh, streams));
        const auto topology = BuildRayTracingTLASStructuralSignature(first);
        ASSERT_EQ(topology.records.size(), 2u);
        for (uint32 i = 0; i < 2; ++i)
        {
            const auto& instance = first.instances[i];
            const auto material = i == 0 ? nearMaterial : farMaterial;
            EXPECT_EQ(instance.entityId, 41u + i);
            EXPECT_EQ(instance.desc.instanceId, i);
            EXPECT_EQ(instance.materialId, Pack(material));
            EXPECT_EQ(instance.material.materialId, Pack(material));
            EXPECT_TRUE(instance.material.sourceMaterialValid);
            EXPECT_EQ(instance.materialContentRevision, registry.GetContentRevision(material));
            EXPECT_EQ(topology.records[i].materialId, Pack(material));
            EXPECT_EQ(topology.records[i].meshContentRevision, registry.GetContentRevision(mesh));
        }
        EXPECT_FLOAT_EQ(first.instances[1].material.baseColorFactor.x, 0.25f);
        EXPECT_FLOAT_EQ(first.instances[1].desc.transform[3], 150.0f);
        UsePlannedUV(first.instances[1]);
        ASSERT_TRUE(Build()) << error;
        ++revisions[0];
        EXPECT_FALSE(Build()); // A stale material revision cannot qualify a Scene GI hit.

        auto& other = scene.GetMutableObject(1);
        other.worldMatrix[3][0] = -60.0f;
        const auto moved = plan();
        ASSERT_EQ(moved.instances.size(), 2u);
        ASSERT_NO_FATAL_FAILURE(CheckPagedL0(moved, mesh, streams));
        EXPECT_FLOAT_EQ(moved.instances[1].desc.transform[3], -60.0f);
        EXPECT_EQ(BuildRayTracingTLASStructuralSignature(moved), topology);

        other.hasSkinningPaletteProvider = true;
        const auto skinned = plan();
        ASSERT_EQ(skinned.instances.size(), 1u);
        ASSERT_EQ(skinned.skips.size(), 1u);
        EXPECT_EQ(skinned.skips[0].objectIndex, 1u);
        EXPECT_EQ(skinned.skips[0].reason, RayTracingSceneSkipReason::SkinnedGeometryUnsupported);
        EXPECT_EQ(skinned.instances[0].entityId, 41u);
        ASSERT_NO_FATAL_FAILURE(CheckPagedL0(skinned, mesh, streams));
    }

    TEST_F(SceneGIMaterialValidation, PagedMeshRayPlanRejectsStaleHandlesAndPreservesL0AcrossAbort)
    {
        const RenderResourceHandle mesh{1, 1}, material{2, 1}, next{1, 2}, nextMaterial{3, 1};
        PagedStreams before, after;
        ASSERT_NO_FATAL_FAILURE(PublishPagedMesh(mesh, 17, before));
        ASSERT_NO_FATAL_FAILURE(Publish(material, {}));
        const auto original = Plan(mesh, material, RenderMaterialMode::Opaque);
        ASSERT_EQ(original.instances.size(), 1u);
        ASSERT_NO_FATAL_FAILURE(CheckPagedL0(original, mesh, before));
        const auto key = original.blasBuilds.front().key;

        ASSERT_TRUE(status.CompareExchange(mesh, {1, State::GPUReady}, {1, State::ReplacementQueued}, Writer::Update));
        ASSERT_TRUE(status.CompareExchange(mesh, {1, State::ReplacementQueued}, {1, State::Replacing}, Writer::Render));
        ASSERT_TRUE(registry.BeginPending(mesh, RenderResourceKind::Mesh, {}, AssetId{91},
                                         RenderResourceContentOperation::Replace, 18));
        ASSERT_TRUE(registry.SetPendingMeshMetadata(mesh, MeshUploadCreateInfo{}, {}));
        EXPECT_EQ(registry.GetPendingSourceRevision(mesh), 18u);
        EXPECT_EQ(registry.GetCommittedSourceRevision(mesh), 17u);
        ASSERT_TRUE(registry.ResolveVirtualGeometryBuffers(mesh));
        const auto pending = Plan(mesh, material, RenderMaterialMode::Opaque);
        ASSERT_NO_FATAL_FAILURE(CheckPagedL0(pending, mesh, before));
        EXPECT_EQ(pending.blasBuilds.front().key, key);
        ASSERT_TRUE(registry.RetirePending(mesh));
        ASSERT_TRUE(status.CompareExchange(mesh, {1, State::Replacing}, {1, State::GPUReady}, Writer::Render));
        const auto restored = Plan(mesh, material, RenderMaterialMode::Opaque);
        ASSERT_NO_FATAL_FAILURE(CheckPagedL0(restored, mesh, before));
        EXPECT_EQ(restored.blasBuilds.front().key, key);

        ASSERT_TRUE(status.CompareExchange(mesh, {1, State::GPUReady}, {1, State::Evicting}, Writer::Update));
        EXPECT_FALSE(registry.ResolveVirtualGeometryBuffers(mesh));
        EXPECT_FALSE(Plan(mesh, material, RenderMaterialMode::Opaque).HasWork());
        // This fixture has no device or retirement tracker. Recreate the CPU
        // registry for the next generation instead of faking a GPU release.
        registry.Shutdown();
        ASSERT_TRUE(status.CompareExchange(mesh, {1, State::Evicting}, {1, State::Released}, Writer::Render));
        ASSERT_TRUE(registry.Initialize(&status, &retirement));
        ASSERT_NO_FATAL_FAILURE(PublishPagedMesh(next, 19, after));
        ASSERT_NO_FATAL_FAILURE(Publish(nextMaterial, {}));
        EXPECT_FALSE(registry.ResolveVirtualGeometryBuffers(mesh));
        const auto stale = Plan(mesh, nextMaterial, RenderMaterialMode::Opaque);
        EXPECT_FALSE(stale.HasWork());
        ASSERT_EQ(stale.skips.size(), 1u);
        EXPECT_EQ(stale.skips[0].reason, RayTracingSceneSkipReason::MissingMeshResource);
        const auto current = Plan(next, nextMaterial, RenderMaterialMode::Opaque);
        ASSERT_EQ(current.instances.size(), 1u);
        ASSERT_NO_FATAL_FAILURE(CheckPagedL0(current, next, after));
        EXPECT_NE(current.blasBuilds[0].key, key);
        EXPECT_NE(current.blasBuilds[0].key.meshContentRevision, key.meshContentRevision);
        EXPECT_NE(before.position->GetResourceInstanceId(), after.position->GetResourceInstanceId());
        EXPECT_NE(before.index->GetResourceInstanceId(), after.index->GetResourceInstanceId());
        EXPECT_EQ(current.instances[0].materialId, Pack(nextMaterial));
        EXPECT_EQ(current.instances[0].materialContentRevision, registry.GetContentRevision(nextMaterial));
    }

    TEST_F(SceneGIMaterialValidation, BatchMeshAccessPreservesOrderRangesAndCommittedDataAcrossAbort)
    {
        using Stream = RenderMeshBufferSemantic;
        const RenderResourceHandle mesh{1, 1};
        const RHIBufferRef position(new SceneGIStream(12)), index(new SceneGIStream(4));
        auto vertices = MakeRHIBufferAccessSnapshot(RHIResourceState::VertexBuffer);
        vertices.rangeOverrides = {
            {0, 12, MakeRHIAccessSnapshot(RHIResourceState::ShaderResource, RHIShaderStage::Compute)},
            {24, 12, MakeRHIAccessSnapshot(RHIResourceState::ShaderResource, RHIShaderStage::RayGeneration)}};
        const auto indices = MakeRHIBufferAccessSnapshot(RHIResourceState::IndexBuffer);
        ASSERT_NO_FATAL_FAILURE(Begin(mesh, RenderResourceKind::Mesh, {}));
        ASSERT_TRUE(registry.AddPendingMeshBuffer(mesh, Stream::Position, position, 36, vertices));
        ASSERT_TRUE(registry.AddPendingMeshBuffer(mesh, Stream::Index, index, 12, indices));
        ASSERT_NO_FATAL_FAILURE(Commit(mesh));

        const std::array requests{index.Get(), position.Get(), index.Get(), position.Get()};
        std::vector<RHIBufferAccessSnapshot> expected(requests.size()), result;
        for (size_t i = 0; i < requests.size(); ++i)
            ASSERT_TRUE(registry.ResolveMeshBufferAccess(requests[i], expected[i]));
        ASSERT_EQ(expected[0], indices);
        ASSERT_EQ(expected[1], vertices);
        ASSERT_TRUE(registry.ResolveMeshBufferAccesses(requests, result));
        ASSERT_EQ(result, expected);
        result[1].rangeOverrides.clear();
        EXPECT_EQ(result[3], vertices);

        // Abort before the replacement has allocated streams. The existing
        // committed access ranges remain visible throughout the transaction.
        ASSERT_TRUE(status.CompareExchange(mesh, {1, State::GPUReady}, {1, State::ReplacementQueued}, Writer::Update));
        ASSERT_TRUE(status.CompareExchange(mesh, {1, State::ReplacementQueued}, {1, State::Replacing}, Writer::Render));
        ASSERT_TRUE(registry.BeginPending(mesh, RenderResourceKind::Mesh, {}, AssetId{mesh.slot},
                                          RenderResourceContentOperation::Replace, 2));
        ASSERT_TRUE(registry.ResolveMeshBufferAccesses(requests, result));
        EXPECT_EQ(result, expected);
        ASSERT_TRUE(registry.RetirePending(mesh));
        ASSERT_TRUE(status.CompareExchange(mesh, {1, State::Replacing}, {1, State::GPUReady}, Writer::Render));
        result.clear();
        ASSERT_TRUE(registry.ResolveMeshBufferAccesses(requests, result));
        EXPECT_EQ(result, expected);
        ASSERT_TRUE(registry.ResolveMeshBufferAccesses({}, result));
        EXPECT_TRUE(result.empty());
    }

    TEST_F(SceneGIMaterialValidation, BatchMeshAccessFailsAtomicallyOnlyForRequestedMissingOrAmbiguousOwners)
    {
        using Stream = RenderMeshBufferSemantic;
        const RenderResourceHandle first{1, 1}, second{2, 1};
        const RHIBufferRef common(new SceneGIStream(12)), unique(new SceneGIStream(4));
        const RHIBufferRef pending(new SceneGIStream(12)), missing(new SceneGIStream(12));
        const auto vertices = MakeRHIBufferAccessSnapshot(RHIResourceState::VertexBuffer);
        const auto indices = MakeRHIBufferAccessSnapshot(RHIResourceState::IndexBuffer);
        ASSERT_NO_FATAL_FAILURE(Begin(first, RenderResourceKind::Mesh, {}));
        ASSERT_TRUE(registry.AddPendingMeshBuffer(first, Stream::Position, common, 36, vertices));
        ASSERT_TRUE(registry.AddPendingMeshBuffer(first, Stream::Index, unique, 12, indices));
        ASSERT_NO_FATAL_FAILURE(Commit(first));
        ASSERT_NO_FATAL_FAILURE(Begin(second, RenderResourceKind::Mesh, {}));
        ASSERT_TRUE(registry.AddPendingMeshBuffer(second, Stream::Position, common, 36, vertices));
        ASSERT_TRUE(registry.AddPendingMeshBuffer(second, Stream::Normal, pending, 36, vertices));

        std::vector<RHIBufferAccessSnapshot> result;
        ASSERT_TRUE(registry.ResolveMeshBufferAccesses(std::array{common.Get(), unique.Get()}, result));
        const std::vector<RHIBufferAccessSnapshot> original{vertices, indices};
        ASSERT_EQ(result, original);
        const auto reject = [&](RHIBuffer* bad)
        {
            const std::array requests{unique.Get(), unique.Get(), bad};
            EXPECT_FALSE(registry.ResolveMeshBufferAccesses(requests, result));
            EXPECT_EQ(result, original);
        };
        reject(nullptr);
        reject(missing.Get());
        reject(pending.Get());

        // Publishing the second owner makes only the shared pointer
        // ambiguous, even though the two committed snapshots are equal.
        ASSERT_NO_FATAL_FAILURE(Commit(second));
        reject(common.Get());
        ASSERT_TRUE(registry.ResolveMeshBufferAccesses(std::array{unique.Get(), pending.Get()}, result));
        EXPECT_EQ(result, (std::vector<RHIBufferAccessSnapshot>{indices, vertices}));
    }

    TEST_F(SceneGIMaterialValidation, ResolvesAllEightSlotsWithoutReorderingBaseTextures)
    {
        const RenderResourceHandle mat{1,1}, color{2,1}, linear{3,1}, normal{4,1}, coat{5,1};
        Texture(color, RHIFormat::RGBA8_UNORM_SRGB);
        Texture(linear);
        Texture(normal, RHIFormat::BC5_UNORM);
        Texture(coat, RHIFormat::BC5_SNORM);
        MaterialUploadPayload payload;
        payload.staticDescriptor.shadingModel = MaterialShadingModel::ThinTransmission;
        payload.staticDescriptor.programFamily = GetMaterialProgramFamily(MaterialShadingModel::ThinTransmission);
        payload.staticDescriptor.blendMode = MaterialBlendMode::AlphaBlend;
        payload.staticDescriptor.translucencyPhase = MaterialTranslucencyPhase::Standard;
        payload.staticDescriptor.shadowPolicy = MaterialShadowPolicy::Receive;
        payload.sourceData.alphaMode = MaterialSourceAlphaMode::Blend;
        payload.sourceData.transmission = 0.7f;
        payload.sourceData.thickness = 0.03f;
        payload.sourceData.occlusionStrength = 0.65f;
        payload.sourceData.clearcoatFactor = 0.4f;
        payload.textureBindings = {
            {Slot::ClearcoatNormal, coat}, {Slot::Occlusion, linear}, {Slot::Transmission, linear},
            {Slot::Thickness, linear}, {Slot::Specular, linear}, {Slot::SpecularColor, color},
            {Slot::Clearcoat, linear}, {Slot::ClearcoatRoughness, linear}, {Slot::BaseColor, color},
            {Slot::Normal, normal}};
        auto& map = payload.textureBindings.front();
        map.offset = {0.12f, -0.4f};
        map.scale = {0.7f, 1.7f};
        map.rotation = 0.38f;
        map.wrapS = MaterialUploadWrapMode::MirrorRepeat;
        map.wrapT = MaterialUploadWrapMode::ClampToEdge;
        map.magFilter = MaterialUploadFilterMode::Nearest;
        ASSERT_NO_FATAL_FAILURE(Publish(mat, payload));
        auto m = Base(mat);
        m.sourceTextureFlags = 0x1fcbu;
        m.shadingModel = 3;
        m.flags = static_cast<uint32>(Flag::Transparent | Flag::HasBaseColorTexture | Flag::HasNormalTexture);
        m.clearcoatAndTransmission = {0.4f,0,1,0.7f};
        m.volumeParameters.y = 0.03f;
        m.baseColorTextureTableIndex = 1;
        m.normalTextureTableIndex = 0;
        m.normalMapEncoding = MaterialNormalMapEncoding::XYUnorm;
        materials = {m, m};
        geometry = {Geometry(), Geometry()};
        revisions.assign(2, registry.GetContentRevision(mat));
        ids = {Pack(normal), Pack(color)};
        ASSERT_TRUE(Build()) << error;
        EXPECT_TRUE(error.empty());
        EXPECT_EQ(ids, (std::vector<uint64>{Pack(normal), Pack(color), Pack(linear), Pack(coat)}));
        ASSERT_EQ(records.size(), 2u);
        for (const auto& record : records)
        {
            EXPECT_EQ(record.magic, 0x53474D31u);
            EXPECT_EQ(record.sourceFlags, m.sourceTextureFlags);
            EXPECT_EQ(record.textureIndices, (std::array<uint32,8>{2,2,2,2,1,2,2,3}));
            EXPECT_EQ(record.coatNormalEncoding, 2u);
            EXPECT_EQ(record.occlusionStrength, 0.65f);
            EXPECT_EQ(record.sampling[7].uvOffset, map.offset);
            EXPECT_EQ(record.sampling[7].uvScale, map.scale);
            EXPECT_EQ(record.sampling[7].uvRotation, map.rotation);
            EXPECT_EQ(record.sampling[7].samplerFlags, 14u);
            EXPECT_EQ(record.transport.header, (std::array<uint32,4>{1,0,0,0}));
        }
        ids.resize(2);
        materials.back().normalTextureSampling.samplerFlags = 4;
        Reject(); // The first instance already appended two local identities.
        materials.back() = m;
        materials.back().normalMapEncoding = MaterialNormalMapEncoding::RGBUnorm;
        Reject();
        materials.back() = m;
        std::swap(ids[0], ids[1]);
        Reject();
    }

    TEST_F(SceneGIMaterialValidation, InstanceShadowReceptionIsIndependentOfCastingAndChangesTheSignature)
    {
        const RenderResourceHandle mesh{1,1}, mat{2,1};
        ASSERT_NO_FATAL_FAILURE(MeshStreams(mesh, false));
        ASSERT_NO_FATAL_FAILURE(Publish(mat, MaterialUploadPayload{}));
        static_assert(static_cast<uint32>(Flag::DisableShadowReception) == (1u << 9u));
        for (const bool casts : {false, true})
        {
            const auto receiving = Plan(mesh, mat, RenderMaterialMode::Opaque, casts, true);
            const auto ignored = Plan(mesh, mat, RenderMaterialMode::Opaque, casts, false);
            ASSERT_EQ(receiving.instances.size(), 1u);
            ASSERT_EQ(ignored.instances.size(), 1u);
            const auto& original = receiving.instances.front();
            const auto& changed = ignored.instances.front();
            const auto caster = static_cast<uint32>(Flag::ShadowCaster);
            const auto disabled = static_cast<uint32>(Flag::DisableShadowReception);
            EXPECT_EQ((original.material.flags & caster) != 0u, casts);
            EXPECT_EQ(original.material.flags & disabled, 0u);
            EXPECT_EQ(changed.material.flags, original.material.flags | disabled);
            EXPECT_NE(BuildRayTracingTLASStructuralSignature(receiving),
                      BuildRayTracingTLASStructuralSignature(ignored));
            UsePlannedUV(original);
            ASSERT_TRUE(Build()) << error;
            UsePlannedUV(changed);
            ASSERT_TRUE(Build()) << error;
            materials.front().flags |= 1u << 10u;
            EXPECT_FALSE(Build());
        }
    }

    TEST_F(SceneGIMaterialValidation, FactorOnlyCutoutKeepsItsNormalMapCoordinates)
    {
        const RenderResourceHandle mesh{1,1}, normal{2,1}, mat{3,1}, plain{4,1};
        ASSERT_NO_FATAL_FAILURE(MeshStreams(mesh, false));
        ASSERT_NO_FATAL_FAILURE(Texture(normal, RHIFormat::BC5_UNORM));
        MaterialUploadPayload payload;
        payload.staticDescriptor.blendMode = MaterialBlendMode::Masked;
        payload.sourceData.alphaMode = MaterialSourceAlphaMode::Mask;
        payload.sourceData.alphaCutoff = 0.41f;
        payload.sourceData.baseColorFactor.a = 0.72f;
        ASSERT_NO_FATAL_FAILURE(Publish(plain, payload));
        payload.textureBindings.push_back({Slot::Normal, normal});
        ASSERT_NO_FATAL_FAILURE(Publish(mat, payload));
        const auto plan = Plan(mesh, mat, RenderMaterialMode::Masked);
        ASSERT_EQ(plan.instances.size(), 1u);
        const auto& a = plan.instances[0].alphaTest;
        EXPECT_TRUE(plan.maskedMetadataComplete);
        EXPECT_EQ(a.status, RayTracingMaskedMetadataStatus::Complete);
        EXPECT_TRUE(a.enabled);
        EXPECT_FALSE(a.hasBaseColorTexture);
        EXPECT_EQ(a.baseColorTextureId, 0u);
        EXPECT_EQ(a.baseColorAlpha, 0.72f);
        EXPECT_EQ(a.alphaCutoff, 0.41f);
        EXPECT_TRUE(a.hasUVBuffer);
        EXPECT_EQ(a.baseColorUVSet, 0u);
        EXPECT_EQ(a.uvBuffer, registry.ResolveMeshBuffers(mesh).uvBuffer);
        UsePlannedUV(plan.instances[0]);
        EXPECT_TRUE(Build()) << error;

        const auto factors = Plan(mesh, plain, RenderMaterialMode::Masked);
        ASSERT_EQ(factors.instances.size(), 1u);
        EXPECT_FALSE(factors.instances[0].alphaTest.hasUVBuffer);
        EXPECT_TRUE(factors.maskedMetadataComplete);
    }

    TEST_F(SceneGIMaterialValidation, ExtensionOnlyUV1UsesExactStreamAndNeverAliasesUV0)
    {
        const RenderResourceHandle mesh{1,1}, partial{2,1}, texture{3,1};
        ASSERT_NO_FATAL_FAILURE(MeshStreams(mesh, true));
        ASSERT_NO_FATAL_FAILURE(MeshStreams(partial, false));
        ASSERT_NO_FATAL_FAILURE(Texture(texture));
        for (const bool masked : {false, true})
        {
            const RenderResourceHandle mat{masked ? 5u : 4u, 1};
            const auto mode = masked ? RenderMaterialMode::Masked : RenderMaterialMode::Opaque;
            MaterialUploadPayload payload;
            if (masked)
            {
                payload.staticDescriptor.blendMode = MaterialBlendMode::Masked;
                payload.sourceData.alphaMode = MaterialSourceAlphaMode::Mask;
            }
            payload.textureBindings.push_back({Slot::Occlusion, texture});
            payload.textureBindings[0].uvSet = 1;
            ASSERT_NO_FATAL_FAILURE(Publish(mat, payload));
            const auto plan = Plan(mesh, mat, mode);
            ASSERT_EQ(plan.instances.size(), 1u);
            const auto& a = plan.instances[0].alphaTest;
            EXPECT_TRUE(a.hasUVBuffer);
            EXPECT_EQ(a.baseColorUVSet, 1u);
            EXPECT_EQ(a.uvBuffer, registry.ResolveMeshBuffers(mesh).uv1Buffer);
            EXPECT_NE(a.uvBuffer, registry.ResolveMeshBuffers(mesh).uvBuffer);
            UsePlannedUV(plan.instances[0]);
            ASSERT_TRUE(Build()) << error;
            EXPECT_EQ(records[0].sampling[0].uvSet, 1u);
            const auto missing = Plan(partial, mat, mode);
            ASSERT_EQ(missing.instances.size(), 1u);
            EXPECT_TRUE(missing.maskedMetadataComplete);
            EXPECT_EQ(missing.instances[0].alphaTest.baseColorUVSet, 1u);
            EXPECT_FALSE(missing.instances[0].alphaTest.hasUVBuffer);
            EXPECT_EQ(missing.instances[0].alphaTest.uvBuffer, nullptr);
            UsePlannedUV(missing.instances[0]);
            Reject();
        }
    }

    TEST_F(SceneGIMaterialValidation, MixedUVsPreserveAlphaCutoutButDoNotQualifySceneGI)
    {
        const RenderResourceHandle mesh{1,1}, partial{2,1}, color{3,1}, texture{4,1}, mat{5,1};
        ASSERT_NO_FATAL_FAILURE(MeshStreams(mesh, true));
        ASSERT_NO_FATAL_FAILURE(MeshStreams(partial, false));
        ASSERT_NO_FATAL_FAILURE(Texture(color, RHIFormat::RGBA8_UNORM_SRGB));
        ASSERT_NO_FATAL_FAILURE(Texture(texture));
        MaterialUploadPayload payload;
        payload.staticDescriptor.blendMode = MaterialBlendMode::Masked;
        payload.sourceData.alphaMode = MaterialSourceAlphaMode::Mask;
        payload.textureBindings = {{Slot::Occlusion, texture}, {Slot::BaseColor, color}};
        payload.textureBindings[1].uvSet = 1;
        ASSERT_NO_FATAL_FAILURE(Publish(mat, payload));
        const auto plan = Plan(mesh, mat, RenderMaterialMode::Masked);
        ASSERT_EQ(plan.instances.size(), 1u);
        const auto& a = plan.instances[0].alphaTest;
        ASSERT_TRUE(a.hasResolvedBaseColorTexture);
        EXPECT_EQ(a.baseColorTextureId, Pack(color));
        EXPECT_EQ(a.uvBuffer, registry.ResolveMeshBuffers(mesh).uv1Buffer);
        EXPECT_EQ(a.baseColorUVSet, 1u);
        EXPECT_TRUE(plan.maskedMetadataComplete);
        UsePlannedUV(plan.instances[0]);
        Reject();

        const auto missing = Plan(partial, mat, RenderMaterialMode::Masked);
        EXPECT_FALSE(missing.maskedMetadataComplete);
        EXPECT_TRUE(missing.instances.empty());
        ASSERT_EQ(missing.skips.size(), 1u);
        EXPECT_EQ(missing.skips[0].reason, RayTracingSceneSkipReason::IncompleteMaskedMetadata);

        // Without a base-color cutout, two incompatible extension mappings
        // cannot be collapsed to the first slot's UV stream either.
        const RenderResourceHandle mixed{6,1};
        payload.textureBindings[1] = {Slot::Specular, texture};
        payload.textureBindings[1].uvSet = 1;
        ASSERT_NO_FATAL_FAILURE(Publish(mixed, payload));
        const auto factor = Plan(mesh, mixed, RenderMaterialMode::Masked);
        ASSERT_EQ(factor.instances.size(), 1u);
        EXPECT_TRUE(factor.maskedMetadataComplete);
        EXPECT_FALSE(factor.instances[0].alphaTest.hasUVBuffer);
        UsePlannedUV(factor.instances[0]);
        Reject();
    }

    TEST_F(SceneGIMaterialValidation, ExactTransportRevisionAndBasisAreRequired)
    {
        const RenderResourceHandle mat{7,1};
        MaterialUploadPayload payload;
        auto& t = payload.sourceData.transport;
        t.flags = RVX_MATERIAL_TRANSPORT_ANISOTROPY | RVX_MATERIAL_TRANSPORT_SHEEN;
        t.anisotropyStrength = 0.72f;
        t.anisotropyRotation = -0.4f;
        t.sheenColor = {0.25f,0.55f,0.7f};
        ASSERT_NO_FATAL_FAILURE(Publish(mat, payload));
        materials = {Base(mat)};
        geometry = {Geometry()};
        revisions = {registry.GetContentRevision(mat)};
        ASSERT_TRUE(Build()) << error;
        EXPECT_EQ(records[0].transport.header[1], t.flags);
        EXPECT_EQ(records[0].transport.grain.x, t.anisotropyStrength);
        EXPECT_EQ(records[0].transport.sheen, Vec4(t.sheenColor, t.sheenRoughness));
        EXPECT_TRUE(std::all_of(records[0].textureIndices.begin(), records[0].textureIndices.end(),
                                [](uint32 i) { return i == RVX_INVALID_INDEX; }));
        revisions.clear();
        Reject();
        revisions = {0};
        Reject();
        revisions = {registry.GetContentRevision(mat) + 1};
        Reject();
        revisions = {registry.GetContentRevision(mat)};
        materials[0].materialIdLow++;
        Reject();
        materials[0] = Base(mat);
        materials[0].materialFactors.y = 0.3f;
        Reject();
        materials[0] = Base(mat);
        geometry[0].flags &= ~static_cast<uint32>(Attribute::HasTangentBuffer);
        geometry[0].tangentBufferTableIndex = RVX_INVALID_INDEX;
        Reject();
        geometry[0] = Geometry();
        geometry[0].indexBufferTableIndex = 640;
        Reject();
        geometry[0] = Geometry();
        geometry[0].flags |= static_cast<uint32>(Attribute::IndexFormatUInt16);
        Reject();
        geometry[0] = Geometry();
        geometry[0].normalBufferTableIndex = RVX_INVALID_INDEX;
        Reject();
        geometry.clear();
        Reject();
    }

    TEST_F(SceneGIMaterialValidation, ExtensionSamplingRejectsWrongUVColorSpaceOrUnavailableTexture)
    {
        const RenderResourceHandle texture{2,1}, srgb{3,1}, missing{4,1};
        Texture(texture);
        Texture(srgb, RHIFormat::RGBA8_UNORM_SRGB);
        uint32 slot = 10;
        for (auto handle : {texture, srgb, missing})
        {
            const RenderResourceHandle mat{slot++,1};
            MaterialUploadPayload payload;
            payload.textureBindings.push_back({Slot::Occlusion, handle});
            payload.textureBindings.front().uvSet = 1;
            ASSERT_NO_FATAL_FAILURE(Publish(mat, payload));
            materials = {Base(mat)};
            materials[0].sourceTextureFlags = 8;
            revisions = {registry.GetContentRevision(mat)};
            geometry = {Geometry()};
            Reject();
            geometry[0].baseColorUVSet = 1;
            if (handle == texture)
            {
                ASSERT_TRUE(BuildSceneGIMaterials(registry, materials, geometry, ids, records, error)) << error;
                EXPECT_EQ(records[0].sampling[0].uvSet, 1u);
                ids.clear();
                geometry[0].flags &= ~static_cast<uint32>(Attribute::HasUVBuffer);
                geometry[0].uvBufferTableIndex = RVX_INVALID_INDEX;
            }
            Reject();
        }
    }

    TEST_F(SceneGIMaterialValidation, CapacityBoundaryIsAtomicAcrossMaterialInstances)
    {
        for (uint32 i = 0; i < 641; ++i)
        {
            const RenderResourceHandle texture{i+1,1}, mat{i+1000,1};
            ASSERT_NO_FATAL_FAILURE(Texture(texture));
            MaterialUploadPayload payload;
            payload.textureBindings.push_back({Slot::Occlusion, texture});
            ASSERT_NO_FATAL_FAILURE(Publish(mat, payload));
            auto m = Base(mat);
            m.sourceTextureFlags = 8;
            materials.push_back(m);
            geometry.push_back(Geometry());
            revisions.push_back(registry.GetContentRevision(mat));
        }
        Reject();
        materials.pop_back();
        geometry.pop_back();
        revisions.pop_back();
        ASSERT_TRUE(Build()) << error;
        ASSERT_EQ(ids.size(), 640u);
        EXPECT_EQ(records.back().textureIndices[0], 639u);
    }

    TEST_F(SceneGIMaterialValidation, StraightAlphaCoverageRequiresStandardLitAndMatchingTransparency)
    {
        const RenderResourceHandle color{1,1};
        ASSERT_NO_FATAL_FAILURE(Texture(color, RHIFormat::RGBA8_UNORM_SRGB));
        MaterialUploadPayload payload;
        payload.sourceData.alphaMode = MaterialSourceAlphaMode::Blend;
        payload.sourceData.baseColorFactor.a = 0.38f;
        payload.staticDescriptor.translucencyPhase = MaterialTranslucencyPhase::Standard;
        payload.staticDescriptor.shadowPolicy = MaterialShadowPolicy::Receive;
        payload.textureBindings.push_back({Slot::BaseColor, color});
        geometry = {Geometry()};
        ids = {Pack(color)};
        uint32 slot = 2;
        for (const auto blend : {MaterialBlendMode::AlphaBlend, MaterialBlendMode::Premultiplied})
        {
            const RenderResourceHandle mat{slot++,1};
            payload.staticDescriptor.blendMode = blend;
            ASSERT_NO_FATAL_FAILURE(Publish(mat, payload));
            auto m = Base(mat);
            m.flags = static_cast<uint32>(Flag::Transparent | Flag::HasBaseColorTexture);
            m.sourceTextureFlags = 1;
            m.baseColorTextureTableIndex = 0;
            m.baseColorFactor.a = 0.38f;
            materials = {m};
            revisions = {registry.GetContentRevision(mat)};
            if (blend == MaterialBlendMode::AlphaBlend)
            {
                ASSERT_TRUE(Build()) << error;
                EXPECT_EQ(records[0].sourceFlags, 1u);
                materials[0].flags &= ~static_cast<uint32>(Flag::Transparent);
                Reject();
                materials[0] = m;
                materials[0].clearcoatAndTransmission.w = 0.1f;
            }
            Reject();
        }
        const RenderResourceHandle unlit{slot,1};
        payload.staticDescriptor.blendMode = MaterialBlendMode::AlphaBlend;
        payload.staticDescriptor.shadingModel = MaterialShadingModel::Unlit;
        payload.staticDescriptor.programFamily = GetMaterialProgramFamily(MaterialShadingModel::Unlit);
        payload.sourceData.workflow = MaterialSourceWorkflow::Unlit;
        ASSERT_NO_FATAL_FAILURE(Publish(unlit, payload));
        materials[0].materialIdHigh = unlit.slot;
        materials[0].workflow = static_cast<uint32>(MaterialSourceWorkflow::Unlit);
        materials[0].shadingModel = static_cast<uint32>(MaterialShadingModel::Unlit);
        materials[0].flags |= static_cast<uint32>(Flag::Unlit);
        revisions = {registry.GetContentRevision(unlit)};
        Reject();
    }

    TEST_F(SceneGIMaterialValidation, MaskMustMatchTheSeparateAlphaTableAndCutoff)
    {
        const RenderResourceHandle color{2,1}, mat{3,1};
        ASSERT_NO_FATAL_FAILURE(Texture(color, RHIFormat::RGBA8_UNORM_SRGB));
        MaterialUploadPayload payload;
        payload.staticDescriptor.blendMode = MaterialBlendMode::Masked;
        payload.sourceData.alphaMode = MaterialSourceAlphaMode::Mask;
        payload.sourceData.alphaCutoff = 0.31f;
        payload.textureBindings.push_back({Slot::BaseColor, color});
        ASSERT_NO_FATAL_FAILURE(Publish(mat, payload));
        auto m = Base(mat);
        m.flags = static_cast<uint32>(Flag::AlphaTest | Flag::HasBaseColorTexture);
        m.sourceTextureFlags = 1;
        m.materialFactors.z = 0.31f;
        m.baseColorTextureTableIndex = 0;
        auto g = Geometry();
        g.flags |= static_cast<uint32>(Attribute::AlphaTestEnabled | Attribute::HasBaseColorTexture |
                                       Attribute::HasResolvedBaseColorTexture);
        g.alphaCutoff = 0.31f;
        g.baseColorTextureIdHigh = color.slot;
        g.baseColorTextureIdLow = color.generation;
        g.baseColorTextureTableIndex = 0;
        geometry = {g};
        materials = {m};
        ids = {Pack(color)};
        revisions = {registry.GetContentRevision(mat)};
        ASSERT_TRUE(Build()) << error;
        geometry[0].baseColorTextureIdLow++;
        Reject();
        geometry[0] = g;
        geometry[0].alphaCutoff = 0.5f;
        Reject();
        geometry[0] = g;
        geometry[0].baseColorSamplerFlags = 1;
        Reject();
    }
} // namespace
} // namespace RVX
