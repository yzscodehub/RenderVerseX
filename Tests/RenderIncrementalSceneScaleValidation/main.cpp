#include "GPUScene/GPUSceneUpdate.h"
#include "Render/Renderer/RenderScene.h"
#include "Render/Renderer/RenderSceneDatabase.h"
#include "RenderContracts/RenderFramePacketV5.h"
#include "RenderContracts/RenderSceneUpdate.h"
#include "Resources/RenderResourceRegistry.h"
#include "Resources/RenderRetirementQueue.h"
#include "Runtime/RenderResourceGateway.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace
{
    using Clock = std::chrono::steady_clock;

    RVX::uint64 ElapsedMicroseconds(Clock::time_point begin,
                                    Clock::time_point end)
    {
        return static_cast<RVX::uint64>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                end - begin)
                .count());
    }

    constexpr RVX::uint64 PackHandle(RVX::uint32 index,
                                     RVX::uint32 generation)
    {
        return (static_cast<RVX::uint64>(generation) << 32U) |
               (static_cast<RVX::uint64>(index) + 1U);
    }

    class RegistryFixture final
    {
    public:
        RegistryFixture()
            : gateway(MakeConfig())
        {
            EXPECT_TRUE(registry.Initialize(&gateway.GetStatusTable(),
                                            &retirement));
        }

        ~RegistryFixture()
        {
            registry.Shutdown();
        }

        RVX::RenderResourceHandle AddReady(
            RVX::AssetId asset,
            RVX::RenderResourceKind kind,
            bool meshMetadata)
        {
            const RVX::RenderResourceReserveResult reserved =
                gateway.ReserveResource(asset, kind);
            EXPECT_EQ(reserved.code, RVX::RenderResourceReserveCode::Reserved);
            const RVX::RenderResourceHandle handle = reserved.handle;
            const RVX::PackedRenderResourceStatus reservedStatus{
                handle.generation,
                RVX::RenderResourcePublicState::Reserved,
                RVX::RenderResourceFailureCode::None};
            RVX::PackedRenderResourceStatus queued = reservedStatus;
            queued.state = RVX::RenderResourcePublicState::UploadQueued;
            EXPECT_TRUE(gateway.GetStatusTable().CompareExchange(
                handle,
                reservedStatus,
                queued,
                RVX::RenderStatusWriter::Update));
            RVX::PackedRenderResourceStatus uploading = queued;
            uploading.state = RVX::RenderResourcePublicState::Uploading;
            EXPECT_TRUE(gateway.GetStatusTable().CompareExchange(
                handle,
                queued,
                uploading,
                RVX::RenderStatusWriter::Render));
            EXPECT_TRUE(registry.BeginPending(handle, kind, {}));
            if (meshMetadata)
            {
                RVX::MeshUploadCreateInfo createInfo;
                createInfo.indexCount = 3;
                EXPECT_TRUE(registry.SetPendingMeshMetadata(
                    handle,
                    createInfo,
                    {{0,
                      3,
                      0,
                      RVX::MeshUploadPrimitiveTopology::Triangles}}));
            }
            EXPECT_TRUE(registry.Commit(handle));
            RVX::PackedRenderResourceStatus ready = uploading;
            ready.state = RVX::RenderResourcePublicState::GPUReady;
            EXPECT_TRUE(gateway.GetStatusTable().CompareExchange(
                handle,
                uploading,
                ready,
                RVX::RenderStatusWriter::Render));
            return handle;
        }

        static RVX::RenderTransportConfig MakeConfig()
        {
            RVX::RenderTransportConfig config;
            config.statusSlotCapacity = 1024;
            config.uploadRequestCapacity = 8;
            config.uploadByteCapacity = 1024;
            return config;
        }

        RVX::RenderResourceGateway gateway;
        RVX::RenderRetirementQueue retirement;
        RVX::RenderResourceRegistry registry;
    };

    RVX::RenderPrimitiveSnapshot MakePrimitive(
        RVX::uint64 objectId,
        RVX::RenderResourceHandle mesh,
        RVX::RenderResourceHandle material,
        const RVX::Vec3& position,
        RVX::uint32 entitySlot,
        RVX::uint32 entityGeneration = 0)
    {
        RVX::RenderPrimitiveSnapshot primitive;
        primitive.objectId = objectId;
        primitive.source = {
            .sceneRuntimeId = 1,
            .entitySlot = entitySlot,
            .entityGeneration = entityGeneration,
        };
        primitive.mesh = mesh;
        primitive.material = material;
        primitive.worldTransform = RVX::Mat4Identity();
        primitive.worldTransform[3] = RVX::Vec4(position, 1.0F);
        primitive.previousWorldTransform = primitive.worldTransform;
        primitive.boundsMin = position - RVX::Vec3(1.0F);
        primitive.boundsMax = position + RVX::Vec3(1.0F);
        primitive.flags = 0x7U;
        primitive.layerMask = ~0U;
        primitive.sortKey = objectId;
        return primitive;
    }

    std::unique_ptr<const RVX::RenderFramePacketV5> MakeFrame(
        RVX::uint64 sequence,
        RVX::uint64 requiredRevision,
        RVX::uint64 worldRevision = 17)
    {
        RVX::RenderFrameHeaderV5 header;
        header.sequence = sequence;
        header.requiredSceneRevision = requiredRevision;
        header.worldRevision = worldRevision;
        header.temporalEpoch = 1;
        header.viewFamilyId = 1;
        header.surfaceGeneration = 1;
        header.configurationRevision = 1;
        header.formatRevision = 1;
        header.simulationTick = sequence - 1;
        header.deterministicSeed =
            (0xc2b2ae35U ^ static_cast<RVX::uint32>(sequence)) | 1U;
        header.outputWidth = 1280;
        header.outputHeight = 720;
        RVX::RenderViewSnapshot view;
        view.identity = {
            .sceneRuntimeId = 1,
            .cameraEntityPacked = 1,
            .subViewIndex = 0,
        };
        view.cameraCutRevision = 1;
        view.viewportWidth = 1280;
        view.viewportHeight = 720;
        RVX::RenderExtractionDiagnostics diagnostics;
        diagnostics.code = RVX::RenderExtractionCode::Complete;
        diagnostics.complete = true;
        return RVX::RenderFramePacketV5::Create(
            header,
            view,
            RVX::RenderFrameSettings{},
            RVX::RenderFrameCaptureRequest{},
            diagnostics);
    }

    void SettleTemporalHistory(
        RVX::RenderScene& scene,
        const RVX::RenderSceneDatabase& database,
        const RVX::RenderResourceRegistry& registry,
        RVX::uint64 sequence)
    {
        const auto frame = MakeFrame(sequence, database.GetRevision());
        ASSERT_NE(frame, nullptr);
        const RVX::RenderFrameApplyResult result =
            scene.ApplyFrameV5(*frame, database, registry);
        ASSERT_TRUE(result.IsApplied());
        scene.MarkAcceptedFrameRendered();
    }
} // namespace

TEST(RenderIncrementalSceneScaleValidation,
     StaticAndOnePercentDirtyRetainedWorkUsesExactChangedObjects)
{
    constexpr std::array<RVX::uint32, 3> objectCounts = {
        1'000,
        10'000,
        100'000,
    };
    RegistryFixture resources;
    const RVX::RenderResourceHandle mesh = resources.AddReady(
        {9100}, RVX::RenderResourceKind::Mesh, true);
    const RVX::RenderResourceHandle material = resources.AddReady(
        {9101}, RVX::RenderResourceKind::Material, false);

    for (RVX::uint32 objectCount : objectCounts)
    {
        SCOPED_TRACE(::testing::Message()
                     << "objectCount=" << objectCount);
        RVX::RenderSceneMutationAccumulator reset;
        reset.Begin(0, true);
        for (RVX::uint32 index = 0; index < objectCount; ++index)
        {
            ASSERT_TRUE(reset.UpsertPrimitive(
                MakePrimitive(
                    static_cast<RVX::uint64>(index) + 1U,
                    mesh,
                    material,
                    {static_cast<RVX::float32>(index), 0.0F, 0.0F},
                    index),
                true));
        }

        RVX::RenderSceneDatabase database;
        const Clock::time_point databaseFullBegin = Clock::now();
        ASSERT_TRUE(database.Apply(reset.Build(1)).IsApplied());
        const Clock::time_point databaseFullEnd = Clock::now();
        RVX::RenderScene scene;
        const auto initialFrame = MakeFrame(1, 1);
        ASSERT_NE(initialFrame, nullptr);
        const Clock::time_point retainedFullBegin = Clock::now();
        ASSERT_TRUE(scene.ApplyFrameV5(
            *initialFrame, database, resources.registry).IsApplied());
        const Clock::time_point retainedFullEnd = Clock::now();
        EXPECT_EQ(scene.GetRetainedStats().lastRebuiltObjectCount,
                  objectCount);
        scene.MarkAcceptedFrameRendered();
        SettleTemporalHistory(scene, database, resources.registry, 2);

        const auto staticFrame = MakeFrame(3, 1);
        ASSERT_NE(staticFrame, nullptr);
        const Clock::time_point staticBegin = Clock::now();
        const RVX::RenderFrameApplyResult staticResult =
            scene.ApplyFrameV5(*staticFrame, database, resources.registry);
        const Clock::time_point staticEnd = Clock::now();
        ASSERT_TRUE(staticResult.IsApplied());
        EXPECT_FALSE(staticResult.sceneMutated);
        EXPECT_EQ(scene.GetRetainedStats().lastRebuiltObjectCount, 0U);
        EXPECT_TRUE(scene.GetGPUSceneChangedObjectIds().empty());
        scene.MarkAcceptedFrameRendered();

        const RVX::uint32 dirtyCount = objectCount / 100U;
        RVX::RenderSceneMutationAccumulator update;
        update.Begin(1);
        for (RVX::uint32 index = 0; index < objectCount; index += 100U)
        {
            ASSERT_TRUE(update.UpsertPrimitive(MakePrimitive(
                static_cast<RVX::uint64>(index) + 1U,
                mesh,
                material,
                {static_cast<RVX::float32>(index), 1.0F, 0.0F},
                index)));
        }
        const Clock::time_point databaseDirtyBegin = Clock::now();
        ASSERT_TRUE(database.Apply(update.Build(2)).IsApplied());
        const Clock::time_point databaseDirtyEnd = Clock::now();

        const auto dirtyFrame = MakeFrame(4, 2);
        ASSERT_NE(dirtyFrame, nullptr);
        const Clock::time_point retainedDirtyBegin = Clock::now();
        const RVX::RenderFrameApplyResult dirtyResult =
            scene.ApplyFrameV5(*dirtyFrame, database, resources.registry);
        const Clock::time_point retainedDirtyEnd = Clock::now();
        ASSERT_TRUE(dirtyResult.IsApplied());
        EXPECT_TRUE(dirtyResult.sceneMutated);
        EXPECT_EQ(scene.GetObjectCount(), objectCount);
        EXPECT_EQ(scene.GetDrawCount(), objectCount);
        EXPECT_EQ(scene.GetRetainedStats().lastRebuiltObjectCount,
                  dirtyCount);
        EXPECT_EQ(scene.GetRetainedStats().lastRemovedObjectCount, 0U);
        EXPECT_EQ(scene.GetGPUSceneChangedObjectIds().size(), dirtyCount);
        EXPECT_TRUE(scene.GetGPUSceneRemovedObjectIds().empty());

        const std::string scale = std::to_string(objectCount);
        RecordProperty(
            "render_scene_" + scale + "_database_full_us",
            ElapsedMicroseconds(databaseFullBegin, databaseFullEnd));
        RecordProperty(
            "render_scene_" + scale + "_retained_full_us",
            ElapsedMicroseconds(retainedFullBegin, retainedFullEnd));
        RecordProperty(
            "render_scene_" + scale + "_static_us",
            ElapsedMicroseconds(staticBegin, staticEnd));
        RecordProperty(
            "render_scene_" + scale + "_database_one_percent_us",
            ElapsedMicroseconds(databaseDirtyBegin, databaseDirtyEnd));
        RecordProperty(
            "render_scene_" + scale + "_retained_one_percent_us",
            ElapsedMicroseconds(retainedDirtyBegin, retainedDirtyEnd));
    }
}

TEST(RenderIncrementalSceneScaleValidation,
     ContinuousOnePercentMotionPublishesOnlyMovingAndSettlingObjects)
{
    using namespace RVX;
    RegistryFixture resources;
    const auto mesh = resources.AddReady({9150}, RenderResourceKind::Mesh, true);
    for (const uint32 count : {1'000U, 10'000U, 100'000U})
    {
        SCOPED_TRACE(count);
        const uint32 moving = count / 100U;
        RenderSceneDatabase database;
        RenderScene scene;
        GPUSceneUpdate gpu;
        RenderSceneMutationAccumulator reset;
        reset.Begin(0, true);
        for (uint32 i = 0; i < count; ++i)
            ASSERT_TRUE(reset.UpsertPrimitive(MakePrimitive(i + 1U, mesh, {},
                {static_cast<float32>(i), 0, 0}, i), true));
        ASSERT_TRUE(database.Apply(reset.Build(1)).IsApplied());

        uint64 applyUs = 0;
        uint64 publicationUs = 0;
        uint64 presentUs = 0;
        uint64 rebuilt = 0;
        uint64 published = 0;
        // Bootstrap and settle once, move the same set for three frames,
        // switch to a disjoint set, stop, then verify a truly static frame.
        for (uint64 sequence = 1; sequence <= 8; ++sequence)
        {
            SCOPED_TRACE(sequence);
            const bool moves = sequence >= 3 && sequence <= 6;
            if (moves)
            {
                RenderSceneMutationAccumulator delta;
                delta.Begin(database.GetRevision());
                for (uint32 i = sequence == 6 ? 1U : 0U; i < count; i += 100U)
                    ASSERT_TRUE(delta.UpsertPrimitive(MakePrimitive(i + 1U, mesh, {},
                        {static_cast<float32>(i), static_cast<float32>(sequence), 0}, i)));
                ASSERT_TRUE(database.Apply(delta.Build(database.GetRevision() + 1)).IsApplied());
            }
            const auto frame = MakeFrame(sequence, database.GetRevision());
            ASSERT_NE(frame, nullptr);
            const auto before = Clock::now();
            const auto result = scene.ApplyFrameV5(*frame, database, resources.registry);
            const auto applied = Clock::now();
            ASSERT_TRUE(result.IsApplied());
            const auto& changed = scene.GetGPUSceneChangedObjectIds();
            const auto& removed = scene.GetGPUSceneRemovedObjectIds();
            const auto upload = scene.IsFullGPUSceneMutation()
                ? gpu.Publish(scene, resources.registry)
                : gpu.PublishIncremental(scene, changed, removed, resources.registry);
            const auto committed = Clock::now();
            ASSERT_EQ(upload.failureReason, GPUScenePublicationFailureReason::None);
            ASSERT_TRUE(upload.complete);
            ASSERT_EQ(upload.committedSourceSequence, sequence);
            const auto presentStart = Clock::now();
            scene.MarkAcceptedFrameRendered();
            ASSERT_TRUE(scene.CommitPendingPresentedSceneReceipt(sequence));
            const auto end = Clock::now();
            if (sequence < 3)
                continue;
            applyUs += ElapsedMicroseconds(before, applied);
            publicationUs += ElapsedMicroseconds(applied, committed);
            presentUs += ElapsedMicroseconds(presentStart, end);
            rebuilt += scene.GetRetainedStats().lastRebuiltObjectCount;
            published += upload.candidateObjectCount;
            const uint32 expected = sequence == 8 ? 0U : sequence == 6 ? moving * 2U : moving;
            EXPECT_EQ(scene.GetRetainedStats().fullRebuildCount, 1U);
            EXPECT_EQ(upload.mutationTotals.fullPublicationCount, 1U);
            EXPECT_EQ(scene.GetRetainedStats().lastRebuiltObjectCount, moves ? moving : 0U);
            EXPECT_EQ(upload.candidateObjectCount, expected);
            EXPECT_EQ(upload.updateCount, expected);
            EXPECT_TRUE(removed.empty());
            EXPECT_EQ(changed.size(), expected);
            auto sorted = changed;
            std::sort(sorted.begin(), sorted.end());
            EXPECT_EQ(std::adjacent_find(sorted.begin(), sorted.end()), sorted.end());
            if (sorted.size() == expected)
            {
                for (uint32 i = 0; i < expected; ++i)
                {
                    const uint32 index = sequence == 6 ? (i / 2U) * 100U + i % 2U
                        : i * 100U + (sequence == 7 ? 1U : 0U);
                    ASSERT_EQ(sorted[i], index + 1U);
                }
            }
        }
        const auto prefix = "render_scene_" + std::to_string(count) + "_continuous_";
        RecordProperty(prefix + "apply_us", applyUs);
        RecordProperty(prefix + "publish_us", publicationUs);
        RecordProperty(prefix + "present_us", presentUs);
        RecordProperty(prefix + "rebuilt_objects", rebuilt);
        RecordProperty(prefix + "published_objects", published);
        RecordProperty(prefix + "full_publications", gpu.GetStats().mutationTotals.fullPublicationCount);
    }
}

TEST(RenderIncrementalSceneScaleValidation,
     HighChurnAndMultipleMaterialsKeepGenerationSafeIncrementalIdentity)
{
    constexpr RVX::uint32 objectCount = 10'000;
    constexpr RVX::uint32 replacedCount = 1'000;
    constexpr RVX::uint32 updatedCount = 1'000;
    RegistryFixture resources;
    const RVX::RenderResourceHandle mesh = resources.AddReady(
        {9200}, RVX::RenderResourceKind::Mesh, true);
    const RVX::RenderResourceHandle materialA = resources.AddReady(
        {9201}, RVX::RenderResourceKind::Material, false);
    const RVX::RenderResourceHandle materialB = resources.AddReady(
        {9202}, RVX::RenderResourceKind::Material, false);

    RVX::RenderSceneMutationAccumulator reset;
    reset.Begin(0, true);
    for (RVX::uint32 index = 0; index < objectCount; ++index)
    {
        ASSERT_TRUE(reset.UpsertPrimitive(
            MakePrimitive(
                PackHandle(index, 1),
                mesh,
                index % 2U == 0U ? materialA : materialB,
                {static_cast<RVX::float32>(index), 0.0F, 0.0F},
                index,
                1),
            true));
    }
    RVX::RenderSceneDatabase database;
    ASSERT_TRUE(database.Apply(reset.Build(1)).IsApplied());
    RVX::RenderScene scene;
    const auto initialFrame = MakeFrame(1, 1);
    ASSERT_NE(initialFrame, nullptr);
    ASSERT_TRUE(scene.ApplyFrameV5(
        *initialFrame, database, resources.registry).IsApplied());
    scene.MarkAcceptedFrameRendered();
    SettleTemporalHistory(scene, database, resources.registry, 2);

    RVX::RenderSceneMutationAccumulator churn;
    churn.Begin(1);
    for (RVX::uint32 index = 0; index < replacedCount; ++index)
    {
        ASSERT_TRUE(churn.RemovePrimitive(PackHandle(index, 1)));
        ASSERT_TRUE(churn.UpsertPrimitive(
            MakePrimitive(
                PackHandle(index, 2),
                mesh,
                materialB,
                {static_cast<RVX::float32>(index), 2.0F, 0.0F},
                index,
                2),
            true));
    }
    for (RVX::uint32 index = replacedCount;
         index < replacedCount + updatedCount;
         ++index)
    {
        ASSERT_TRUE(churn.UpsertPrimitive(MakePrimitive(
            PackHandle(index, 1),
            mesh,
            index % 2U == 0U ? materialB : materialA,
            {static_cast<RVX::float32>(index), 3.0F, 0.0F},
            index,
            1)));
    }
    ASSERT_TRUE(database.Apply(churn.Build(2)).IsApplied());

    const auto churnFrame = MakeFrame(3, 2);
    ASSERT_NE(churnFrame, nullptr);
    const RVX::RenderFrameApplyResult result =
        scene.ApplyFrameV5(*churnFrame, database, resources.registry);
    ASSERT_TRUE(result.IsApplied());
    EXPECT_EQ(scene.GetObjectCount(), objectCount);
    EXPECT_EQ(scene.GetRetainedStats().lastRebuiltObjectCount,
              replacedCount + updatedCount);
    EXPECT_EQ(scene.GetRetainedStats().lastRemovedObjectCount,
              replacedCount);
    EXPECT_EQ(scene.GetGPUSceneChangedObjectIds().size(),
              replacedCount + updatedCount);
    EXPECT_EQ(scene.GetGPUSceneRemovedObjectIds().size(), replacedCount);
    EXPECT_EQ(scene.FindObject(PackHandle(0, 1)), nullptr);
    ASSERT_NE(scene.FindObject(PackHandle(0, 2)), nullptr);
    EXPECT_EQ(scene.FindObject(PackHandle(0, 2))->material, materialB);
}
