#include "Graph/RenderSetupRecorder.h"
#include "Render/Passes/DirectDrawPacketBatch.h"
#include "Render/Passes/MeshPassProcessor.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Policy/RenderFramePlanCompiler.h"
#include "Render/Policy/RenderPolicyResolver.h"
#include "Render/Renderer/RenderDrawPlan.h"
#include "Render/Renderer/RenderScene.h"
#include "Render/Submission/RenderInstanceBatchPlan.h"
#include "Renderer/FrameInstanceBatchCache.h"
#include "Renderer/FramePolicyCompiler.h"
#include "Renderer/SceneDrawPreparation.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <future>
#include <limits>
#include <memory>
#include <set>
#include <type_traits>
#include <utility>
#include <vector>

using namespace RVX;

namespace RVX
{
    class SceneRendererTestAccess final
    {
    public:
        static void SetStreams(PreparedSceneDraws& draws, const SceneMeshPassPreparation& streams,
                               bool cameraOnly = false)
        {
            draws.m_meshPasses = std::make_shared<const SceneMeshPassPreparation>(streams);
            if (!cameraOnly)
                draws.m_immutablePacketSource = draws.m_meshPasses;
        }

        static void CheckDirectIds(const FrameInstanceBatchCache& cache, uint64 sequence, uint32 view)
        {
            for (const auto* lane : {&cache.m_depth, &cache.m_opaque, &cache.m_shadow})
                for (const auto& packet : lane->direct.packets)
                {
                    EXPECT_EQ(sequence, packet.packetId.frameSequence);
                    EXPECT_EQ(view, packet.packetId.viewOrdinal);
                    EXPECT_EQ(packet.sourcePacketIndex, packet.packetId.sourcePacketIndex);
                    EXPECT_EQ(packet.packet.objectId, packet.packetId.objectId);
                }
        }

        static RenderPolicyDiagnostics Compile(
            const FramePolicyInput& input, const PreparedSceneDraws& draws,
            FrameInstanceBatchCache& cache, std::shared_ptr<const PreparedSceneDraws> previous,
            RenderFrameExecutionPlan plan)
        {
            cache.m_priorDirect = {std::move(previous), std::move(plan)};
            return FramePolicyCompiler::Compile(input, draws, cache);
        }
    };
}

namespace
{
    constexpr uint64 kFrameSequence = 701;
    constexpr uint32 kViewOrdinal = 3;

    class TestClassificationBindingResolver final
        : public IRenderDrawClassificationBindingResolver
    {
    public:
        void Resolve(RenderDrawPacket& packet) const override
        {
            packet.arguments.indexCount += 17;
            packet.arguments.firstIndex += 5;
            packet.arguments.vertexOffset += 3;
            packet.materialInstanceKey.textureBindingHash = 0x9a71U;
            packet.materialInstanceKey.parameterTableCompatible = true;
        }
    };

    class SurfacePathBindingResolver final
        : public IRenderDrawClassificationBindingResolver
    {
    public:
        void Resolve(RenderDrawPacket& packet) const override
        {
            switch (packet.objectId)
            {
                case 101:
                case 102:
                    packet.pipelineKey.surfacePathEligibility =
                        SurfacePathEligibility::DeferredOpaque;
                    break;
                case 103:
                case 104:
                    packet.pipelineKey.surfacePathEligibility =
                        SurfacePathEligibility::ForwardTranslucency;
                    break;
                default:
                    packet.pipelineKey.surfacePathEligibility =
                        SurfacePathEligibility::Unsupported;
                    break;
            }
        }
    };

    MeshBatch MakeBatch(uint64 objectId,
                        uint32 objectIndex,
                        uint32 submeshIndex,
                        RenderMaterialMode mode,
                        RenderResourceHandle mesh,
                        RenderResourceHandle material)
    {
        MeshBatch batch;
        batch.objectId = objectId;
        batch.mesh = mesh;
        batch.material = material;
        batch.submeshIndex = submeshIndex;
        batch.primitiveData = objectIndex;
        batch.indexType = MeshUploadIndexType::UInt32;
        batch.geometry = {
            submeshIndex * 3U,
            3U,
            0,
            MeshUploadPrimitiveTopology::Triangles};
        batch.materialMode = mode;
        batch.flags = RenderBatchFlags::CastsShadow |
                      RenderBatchFlags::ReceivesShadow;
        if (mode == RenderMaterialMode::Masked)
        {
            batch.flags |= RenderBatchFlags::Masked;
        }
        if (mode == RenderMaterialMode::Transparent)
        {
            batch.flags |= RenderBatchFlags::Transparent;
        }
        return batch;
    }

    RenderObject MakeObject(uint64 objectId,
                            uint32 objectIndex,
                            uint32 layerMask,
                            const Vec3& position,
                            RenderMaterialMode mode,
                            uint32 meshSlot,
                            uint32 materialSlot)
    {
        RenderObject object;
        object.entityId = objectId;
        object.worldMatrix = MakeTranslation(position);
        object.bounds = AABB(position - Vec3{0.5f}, position + Vec3{0.5f});
        object.mesh = {meshSlot, 1};
        object.material = {materialSlot, 1};
        object.layerMask = layerMask;
        object.drawable = true;
        object.visible = true;
        object.castsShadow = true;
        object.receivesShadow = true;
        object.meshBatchesAuthoritative = true;
        object.meshBatches.push_back(MakeBatch(objectId,
                                                objectIndex,
                                                0,
                                                mode,
                                                object.mesh,
                                                object.material));
        return object;
    }

    RenderScene MakeScene()
    {
        RenderScene scene;
        scene.AddObject(MakeObject(101,
                                   0,
                                   0x1U,
                                   Vec3{0.0f, 0.0f, 1.0f},
                                   RenderMaterialMode::Opaque,
                                   11,
                                   21));
        scene.AddObject(MakeObject(102,
                                   1,
                                   0x2U,
                                   Vec3{0.0f, 0.0f, 2.0f},
                                   RenderMaterialMode::Masked,
                                   12,
                                   22));
        scene.AddObject(MakeObject(103,
                                   2,
                                   0x1U,
                                   Vec3{0.0f, 0.0f, 30.0f},
                                   RenderMaterialMode::Transparent,
                                   13,
                                   23));
        scene.AddObject(MakeObject(104,
                                   3,
                                   0x1U,
                                   Vec3{0.0f, 0.0f, 10.0f},
                                   RenderMaterialMode::Transparent,
                                   14,
                                   24));
        return scene;
    }

    MeshPassProcessorInput MakeInput(
        const RenderSceneDrawClassificationEntry& entry,
        uint32 sourceOrdinal,
        float32 viewDepth = 0.0f)
    {
        MeshPassProcessorInput input;
        input.packet = entry.draw.packet;
        input.sourceOrdinal = sourceOrdinal;
        input.viewDepth = viewDepth;
        input.classificationIndex = entry.classificationIndex;
        return input;
    }

    SceneMeshPassPreparation MakePreparation(
        const RenderSceneDrawClassification& classification)
    {
        SceneMeshPassPreparation preparation;
        DepthMeshPassProcessor depth;
        OpaqueMeshPassProcessor opaque;
        TransparentMeshPassProcessor transparent;
        ShadowMeshPassProcessor shadow;

        uint32 depthOpaqueOrdinal = 0;
        uint32 transparentOrdinal = 0;
        uint32 shadowOrdinal = 0;
        for (const RenderSceneDrawClassificationEntry& entry :
             classification.entries)
        {
            const MaterialRenderMode mode = entry.draw.renderMode;
            if (mode != RenderMaterialMode::Transparent)
            {
                const MeshPassProcessorInput input = MakeInput(
                    entry, depthOpaqueOrdinal++, entry.draw.viewSpaceDepth);
                preparation.depth.Record(depth.Process(input));
                preparation.opaque.Record(opaque.Process(input));
            }
            else
            {
                const MeshPassProcessorInput input = MakeInput(
                    entry,
                    transparentOrdinal++,
                    entry.draw.viewSpaceDepth);
                preparation.transparent.Record(transparent.Process(input));
            }

            const MeshPassProcessorInput shadowInput = MakeInput(
                entry, shadowOrdinal++, entry.draw.viewSpaceDepth);
            preparation.shadow.Record(shadow.Process(shadowInput));
        }

        preparation.depth.FinalizeGroups();
        preparation.opaque.FinalizeGroups();
        preparation.shadow.FinalizeGroups();
        preparation.transparent.FinalizeGroups();
        return preparation;
    }

    void SetVisibility(RenderVisibilityResult& visibility,
                       RenderPassKind pass,
                       std::span<const uint8> visible)
    {
        RenderVisibilityPassResult& passVisibility =
            visibility.passes[static_cast<size_t>(pass)];
        passVisibility.pass = pass;
        passVisibility.sourcePacketKnown.assign(visible.size(), 1);
        passVisibility.cpuVisibleBySourcePacket.assign(
            visible.begin(), visible.end());
    }

    RenderVisibilityResult MakeVisibility()
    {
        RenderVisibilityResult visibility;
        visibility.structurallyValid = true;
        visibility.evaluatedCullingMask = ~0U;
        visibility.coarseVisibleObjectMask = {1, 1, 1, 1};
        visibility.cpuVisibleObjectMask = {1, 1, 1, 1};
        // The masked packet is deliberately outside the camera frustum. Shadow
        // planning remains conservative and never consults this camera mask.
        constexpr std::array<uint8, 2> opaqueVisibility = {1, 0};
        constexpr std::array<uint8, 2> transparentVisibility = {1, 1};
        SetVisibility(visibility, RenderPassKind::Depth, opaqueVisibility);
        SetVisibility(visibility, RenderPassKind::Opaque, opaqueVisibility);
        SetVisibility(
            visibility, RenderPassKind::Transparent, transparentVisibility);
        return visibility;
    }

    const MeshPassPacketStream& GetStream(
        const SceneMeshPassPreparation& preparation,
        RenderPassKind pass)
    {
        switch (pass)
        {
            case RenderPassKind::Depth: return preparation.depth;
            case RenderPassKind::Opaque: return preparation.opaque;
            case RenderPassKind::Shadow: return preparation.shadow;
            case RenderPassKind::Transparent: return preparation.transparent;
            default: break;
        }
        ADD_FAILURE() << "Unexpected render pass";
        return preparation.depth;
    }

    RenderPassPolicyFacts MakePolicyFacts(
        RenderPassKind pass,
        const MeshPassPacketStream& stream)
    {
        RenderPassPolicyFacts facts;
        facts.pass = pass;
        facts.requested = true;
        facts.supported = true;
        facts.directAllowed = true;
        facts.gpuDrivenAllowed = pass == RenderPassKind::Depth ||
                                 pass == RenderPassKind::Opaque;
        facts.fixedCountIndirectAllowed = true;
        facts.directShaderReadiness = RenderPolicyReadiness::Ready;
        facts.directPipelineReadiness = RenderPolicyReadiness::Ready;
        facts.directResourceReadiness = RenderPolicyReadiness::Ready;
        facts.gpuDrivenShaderReadiness = RenderPolicyReadiness::Ready;
        facts.gpuDrivenPipelineReadiness = RenderPolicyReadiness::Ready;
        facts.gpuDrivenResourceReadiness = RenderPolicyReadiness::Ready;
        facts.inputPacketCount = stream.stats.inputPacketCount;
        facts.relevantPacketCount = stream.stats.relevantPacketCount;
        facts.candidatePacketCount = stream.stats.gpuCandidatePacketCount;
        facts.directPacketCount = stream.stats.directPacketCount;
        facts.skippedPacketCount = stream.stats.skippedPacketCount;
        facts.drawGroupCount = static_cast<uint32>(stream.groups.size());
        facts.workloadBeneficial = true;
        return facts;
    }

    RenderPolicyResolution ResolvePolicy(
        const SceneMeshPassPreparation& preparation,
        RenderGPUDrivenMode mode)
    {
        RenderPolicyResolverInput input;
        input.request.frameSequence = kFrameSequence;
        input.request.gpuDrivenMode = mode;
        input.viewOrdinal = kViewOrdinal;
        input.view.rendererAllowsGPUDriven = true;
        input.view.viewAllowsGPUDriven = true;
        input.view.implementationAvailable = true;
        input.view.requestedVisibility = RenderVisibilityMode::GpuFrustum;
        input.view.visibilityShaderReadiness = RenderPolicyReadiness::Ready;
        input.view.visibilityPipelineReadiness = RenderPolicyReadiness::Ready;
        input.view.sharedResourceReadiness = RenderPolicyReadiness::Ready;
        input.view.requiredBindingReadiness = RenderPolicyReadiness::Ready;
        input.capabilities.backend = RHIBackendType::DX12;
        input.capabilities.supportsComputeVisibility = true;
        input.capabilities.supportsDescriptorResourceBindings = true;
        input.capabilities.indexedIndirectExecution.supportsFixedCount = true;
        input.capabilities.indexedIndirectExecution.supportsCountBuffer = true;
        input.qualification.backend = RHIBackendType::DX12;
        input.qualification.revision = 1;
        input.qualification.passedGateMask =
            input.qualification.requiredGateMask;
        input.passes = {
            MakePolicyFacts(RenderPassKind::Depth,
                            GetStream(preparation, RenderPassKind::Depth)),
            MakePolicyFacts(RenderPassKind::Opaque,
                            GetStream(preparation, RenderPassKind::Opaque)),
            MakePolicyFacts(RenderPassKind::Shadow,
                            GetStream(preparation, RenderPassKind::Shadow)),
            MakePolicyFacts(
                RenderPassKind::Transparent,
                GetStream(preparation, RenderPassKind::Transparent)),
        };

        EXPECT_TRUE(ValidateRenderPolicyResolverInput(input));
        const RenderPolicyResolution resolution = ResolveRenderPolicy(input);
        EXPECT_TRUE(ValidateRenderPolicyResolution(resolution));
        return resolution;
    }

    RenderViewDrawPlan MakeDrawPlan(
        const RenderSceneDrawClassification& classification,
        const SceneMeshPassPreparation& preparation,
        const RenderVisibilityResult& visibility)
    {
        const RenderViewDrawPlanBuildResult result = BuildRenderViewDrawPlan(
            kFrameSequence, kViewOrdinal, classification, preparation, visibility);
        EXPECT_TRUE(result.IsSuccess());
        return result.plan;
    }

    const RenderPassExecutionPlan& FindPass(
        const RenderFrameExecutionPlan& plan,
        RenderPassKind pass)
    {
        for (const RenderPassExecutionPlan& candidate : plan.passes)
        {
            if (candidate.pass == pass)
            {
                return candidate;
            }
        }
        ADD_FAILURE() << "Missing compiled pass";
        return plan.passes.front();
    }
} // namespace

TEST(RenderDrawPlanValidation,
     ClassificationIsViewIndependentAndProjectionOwnsLayerAndCameraSelection)
{
    const RenderScene scene = MakeScene();
    RenderSceneDrawClassification first;
    RenderSceneDrawClassification repeated;
    ASSERT_TRUE(BuildRenderSceneDrawClassification(scene, first));
    ASSERT_TRUE(BuildRenderSceneDrawClassification(scene, repeated));

    EXPECT_TRUE(first.IsValid());
    EXPECT_EQ(first.stats, repeated.stats);
    ASSERT_EQ(4U, first.entries.size());
    EXPECT_EQ(4U, first.stats.sceneObjectCount);
    EXPECT_EQ(4U, first.stats.classifiedPacketCount);
    EXPECT_EQ(4U, first.stats.classifiedPrimitiveCount);
    EXPECT_EQ(4U, first.stats.materialBindingCount);
    EXPECT_EQ(4U, first.stats.uniqueMaterialCount);

    const std::array<uint8, 4> allVisible = {1, 1, 1, 1};
    std::vector<RenderDrawItem> opaque;
    std::vector<RenderDrawItem> masked;
    std::vector<RenderDrawItem> transparent;
    TransparentDrawListDiagnostics diagnostics;
    ASSERT_TRUE(ProjectRenderSceneDrawClassification(first,
                                                     allVisible,
                                                     0x1U,
                                                     Vec3{0.0f},
                                                     Vec3{0.0f, 0.0f, -1.0f},
                                                     opaque,
                                                     masked,
                                                     transparent,
                                                     &diagnostics));
    EXPECT_EQ(1U, opaque.size());
    EXPECT_TRUE(masked.empty());
    ASSERT_EQ(2U, transparent.size());
    // With equal sort priority, the contract is back-to-front by projected
    // view depth.  The camera looks down -Z, so z=10 is closer in this fixture
    // and z=30 is farther away; the farther item must be submitted first.
    EXPECT_EQ(104U, transparent[0].packet.objectId);
    EXPECT_EQ(103U, transparent[1].packet.objectId);
    EXPECT_TRUE(diagnostics.orderValid);
    EXPECT_TRUE(IsTransparentDrawListStrictlyOrdered(transparent));

    const std::array<uint8, 4> frustumFiltered = {1, 1, 0, 1};
    ASSERT_TRUE(ProjectRenderSceneDrawClassification(first,
                                                     frustumFiltered,
                                                     0x1U,
                                                     Vec3{0.0f},
                                                     Vec3{0.0f, 0.0f, -1.0f},
                                                     opaque,
                                                     masked,
                                                     transparent));
    EXPECT_EQ(1U, opaque.size());
    EXPECT_TRUE(masked.empty());
    ASSERT_EQ(1U, transparent.size());
    EXPECT_EQ(104U, transparent.front().packet.objectId);

    // Projection cannot mutate the frozen scene classification.
    EXPECT_EQ(first.stats, repeated.stats);
    for (size_t index = 0; index < first.entries.size(); ++index)
    {
        EXPECT_EQ(first.entries[index].classificationIndex,
                  repeated.entries[index].classificationIndex);
        EXPECT_EQ(first.entries[index].draw.packet,
                  repeated.entries[index].draw.packet);
        EXPECT_EQ(first.entries[index].layerMask,
                  repeated.entries[index].layerMask);
    }

    RenderSceneDrawClassification drifted = first;
    drifted.entries.front().worldPosition.x += 1.0F;
    EXPECT_FALSE(drifted.IsValid());

    RenderScene hiddenScene;
    RenderObject hidden = MakeObject(201,
                                     0,
                                     0x1U,
                                     Vec3{0.0F, 0.0F, 1.0F},
                                     RenderMaterialMode::Opaque,
                                     31,
                                     41);
    hidden.visible = false;
    hiddenScene.AddObject(std::move(hidden));
    RenderSceneDrawClassification hiddenClassification;
    ASSERT_TRUE(BuildRenderSceneDrawClassification(
        hiddenScene, hiddenClassification));
    const std::array<uint8, 1> malformedVisibleMask = {1};
    ASSERT_TRUE(ProjectRenderSceneDrawClassification(hiddenClassification,
                                                     malformedVisibleMask,
                                                     ~0U,
                                                     Vec3{0.0F},
                                                     Vec3{0.0f, 0.0f, -1.0f},
                                                     opaque,
                                                     masked,
                                                     transparent));
    EXPECT_TRUE(opaque.empty());
    EXPECT_TRUE(masked.empty());
    EXPECT_TRUE(transparent.empty());
}

TEST(RenderDrawPlanValidation, VisibleGroupsUseCanonicalFullKeysAcrossVisibilityChanges)
{
    RenderScene scene;
    constexpr std::array<uint32, 4> meshes{19, 11, 19, 15};
    for (uint32 i = 0; i < meshes.size(); ++i)
    {
        scene.AddObject(MakeObject(101 + i, i, 1, Vec3{0.0f},
                                   RenderMaterialMode::Opaque, meshes[i], 21));
    }
    RenderSceneDrawClassification classification;
    ASSERT_TRUE(BuildRenderSceneDrawClassification(scene, classification));
    const auto streams = MakePreparation(classification);
    auto visibility = MakeVisibility();
    SetVisibility(visibility, RenderPassKind::Transparent, {});
    constexpr std::array<uint8, 4> all{1, 1, 1, 1};
    constexpr std::array<uint8, 4> filtered{0, 1, 1, 0};
    uint64 candidateHash = 0;
    for (const auto& mask : {all, filtered})
    {
        SetVisibility(visibility, RenderPassKind::Depth, mask);
        SetVisibility(visibility, RenderPassKind::Opaque, mask);
        auto result = Detail::BuildRecordingDrawPlan(42, 0, classification, streams,
                                                      visibility, true);
        ASSERT_EQ(result.code, RenderDrawPlanBuildCode::Built);
        ASSERT_TRUE(result.plan.IsValid());
        auto& pass = result.plan.passes[1];
        ASSERT_EQ(pass.pass, RenderPassKind::Opaque);
        ASSERT_EQ(pass.entries.size(), mask.size());
        std::set<RenderDrawGroupKey, RenderDrawGroupKeyLess> groups;
        for (size_t i = 0; i < mask.size(); ++i)
        {
            if (mask[i])
                groups.insert(pass.entries[i].semanticGroup);
        }
        ASSERT_EQ(groups.size(), mask == all ? 3U : 2U);
        EXPECT_EQ(pass.stats.semanticDrawGroupCount, groups.size());
        uint64 expected = 14695981039346656037ULL;
        for (const auto& group : groups)
        {
            const uint64 value = GetStableHash(group);
            for (uint32 shift = 0; shift < 64; shift += 8)
                expected = (expected ^ static_cast<uint8>(value >> shift)) * 1099511628211ULL;
        }
        EXPECT_EQ(pass.stats.semanticGroupHash, expected);
        if (mask == all)
            candidateHash = pass.stats.candidateIdentityHash;
        else
            EXPECT_EQ(candidateHash, pass.stats.candidateIdentityHash);
        ++pass.entries.front().semanticGroup.indexCount;
        EXPECT_FALSE(pass.IsValid());
    }
}

TEST(RenderDrawPlanValidation, ParallelRecordingMatchesAllPassValuesAndCanonicalFailureOrder)
{
    const auto scene = MakeScene();
    RenderSceneDrawClassification classification;
    ASSERT_TRUE(BuildRenderSceneDrawClassification(scene, classification));
    auto streams = MakePreparation(classification);
    auto visibility = MakeVisibility();
    const auto compare = [&]
    {
        const auto serial = BuildRenderViewDrawPlan(42, 0, classification, streams, visibility);
        const auto concurrent = Detail::BuildRecordingDrawPlan(
            42, 0, classification, streams, visibility, true);
        EXPECT_EQ(serial.code, concurrent.code);
        EXPECT_EQ(serial.plan.semanticHash, concurrent.plan.semanticHash);
        EXPECT_EQ(serial.plan.IsValid(), concurrent.plan.IsValid());
        for (size_t i = 0; i < serial.plan.passes.size(); ++i)
        {
            EXPECT_EQ(serial.plan.passes[i].entries, concurrent.plan.passes[i].entries);
            EXPECT_EQ(serial.plan.passes[i].stats, concurrent.plan.passes[i].stats);
        }
        return concurrent.code;
    };
    ASSERT_EQ(compare(), RenderDrawPlanBuildCode::Built);
    ASSERT_FALSE(streams.depth.packets.empty());
    visibility.passes[static_cast<size_t>(RenderPassKind::Depth)].sourcePacketKnown[0] = 0;
    ++streams.shadow.stats.inputPacketCount;
    // Depth must win even if Shadow reports InvalidPreparation first.
    EXPECT_EQ(compare(), RenderDrawPlanBuildCode::MissingVisibility);
}

TEST(RenderDrawPlanValidation,
     PerPassPlanCountsAndHashesAreDeterministicAndStrategyNeutral)
{
    const RenderScene scene = MakeScene();
    RenderSceneDrawClassification classification;
    ASSERT_TRUE(BuildRenderSceneDrawClassification(scene, classification));
    const SceneMeshPassPreparation preparation = MakePreparation(classification);
    const RenderVisibilityResult visibility = MakeVisibility();

    const RenderViewDrawPlan first =
        MakeDrawPlan(classification, preparation, visibility);
    const RenderViewDrawPlan repeated =
        MakeDrawPlan(classification, preparation, visibility);
    ASSERT_TRUE(first.IsValid());
    static_assert(std::is_aggregate_v<RenderViewDrawPlan>);
    EXPECT_FALSE(first.passWitness.Matches(first.passes));
    EXPECT_EQ(first.semanticHash, repeated.semanticHash);
    EXPECT_EQ(first.sceneClassificationHash, classification.stats.semanticHash);

    const RenderPassDrawPlan* depth = first.FindPass(RenderPassKind::Depth);
    const RenderPassDrawPlan* opaque = first.FindPass(RenderPassKind::Opaque);
    const RenderPassDrawPlan* shadow = first.FindPass(RenderPassKind::Shadow);
    const RenderPassDrawPlan* transparent =
        first.FindPass(RenderPassKind::Transparent);
    ASSERT_NE(nullptr, depth);
    ASSERT_NE(nullptr, opaque);
    ASSERT_NE(nullptr, shadow);
    ASSERT_NE(nullptr, transparent);

    const auto expectStats = [](const RenderPassDrawPlanStats& stats,
                                uint32 inputs,
                                uint32 visible,
                                uint32 groups)
    {
        EXPECT_EQ(inputs, stats.inputPacketCount);
        EXPECT_EQ(inputs, stats.semanticPacketCount);
        EXPECT_EQ(inputs, stats.viewCandidatePacketCount);
        EXPECT_EQ(visible, stats.visiblePacketCount);
        EXPECT_EQ(visible, stats.materialBindingCount);
        EXPECT_EQ(visible, stats.visiblePrimitiveCount);
        EXPECT_EQ(groups, stats.semanticDrawGroupCount);
        EXPECT_NE(0U, stats.candidateIdentityHash);
        EXPECT_NE(0U, stats.visibleIdentityHash);
        EXPECT_NE(0U, stats.materialIdentityHash);
        EXPECT_NE(0U, stats.semanticGroupHash);
    };
    expectStats(depth->stats, 2, 1, 1);
    expectStats(opaque->stats, 2, 1, 1);
    expectStats(shadow->stats, 4, 4, 4);
    expectStats(transparent->stats, 2, 2, 2);
    EXPECT_EQ(2U, depth->stats.candidatePrimitiveCount);
    EXPECT_EQ(2U, opaque->stats.candidatePrimitiveCount);
    EXPECT_EQ(4U, shadow->stats.candidatePrimitiveCount);
    EXPECT_EQ(2U, transparent->stats.candidatePrimitiveCount);

    const RenderPolicyResolution directResolution =
        ResolvePolicy(preparation, RenderGPUDrivenMode::ForceDisabled);
    const RenderPolicyResolution gpuResolution =
        ResolvePolicy(preparation, RenderGPUDrivenMode::ForceEnabled);
    const RenderFramePlanCompileResult direct = CompileRenderFrameExecutionPlan(
        directResolution, preparation, first);
    const RenderFramePlanCompileResult gpu = CompileRenderFrameExecutionPlan(
        gpuResolution, preparation, first);
    ASSERT_TRUE(direct.succeeded);
    ASSERT_TRUE(gpu.succeeded);
    EXPECT_TRUE(ValidateRenderFrameExecutionPlanDrawParity(direct.plan, first));
    EXPECT_TRUE(ValidateRenderFrameExecutionPlanDrawParity(gpu.plan, first));

    const RenderPassExecutionPlan& directOpaque =
        FindPass(direct.plan, RenderPassKind::Opaque);
    const RenderPassExecutionPlan& gpuOpaque =
        FindPass(gpu.plan, RenderPassKind::Opaque);
    EXPECT_EQ(0U, directOpaque.gpuEligiblePackets.count);
    EXPECT_EQ(2U, directOpaque.directPackets.count);
    EXPECT_EQ(2U, gpuOpaque.gpuEligiblePackets.count);
    EXPECT_EQ(0U, gpuOpaque.directPackets.count);
    EXPECT_EQ(first.semanticHash,
              MakeDrawPlan(classification, preparation, visibility).semanticHash);

    RenderViewDrawPlan tamperedStats = first;
    ++tamperedStats.passes[0].stats.visiblePacketCount;
    EXPECT_FALSE(tamperedStats.IsValid());
    RenderViewDrawPlan tamperedPacket = first;
    ++tamperedPacket.passes[0].entries.front().packet.objectId;
    EXPECT_FALSE(tamperedPacket.IsValid());
    RenderViewDrawPlan tamperedInstanceArguments = first;
    ++tamperedInstanceArguments.passes[0]
          .entries.front().packet.arguments.instanceCount;
    EXPECT_FALSE(tamperedInstanceArguments.IsValid());
    auto changedOrder = first;
    auto* transparentPlan = &changedOrder.passes[transparent - first.passes.data()];
    ASSERT_FALSE(transparentPlan->entries.empty());
    transparentPlan->entries.front().packet.translucencySortPriority ^= 1;
    EXPECT_FALSE(transparentPlan->IsValid());
    EXPECT_FALSE(changedOrder.IsValid());
    EXPECT_FALSE(CompileRenderFrameExecutionPlan(directResolution, preparation, changedOrder).succeeded);
    auto staleClassification = classification;
    ASSERT_FALSE(staleClassification.entries.empty());
    staleClassification.entries.front().draw.packet.translucencySortPriority ^= 1;
    EXPECT_FALSE(staleClassification.IsValid());

    SceneMeshPassPreparation directPreparation = preparation;
    for (MeshPassPacketStream* stream : {
             &directPreparation.depth,
             &directPreparation.opaque})
    {
        for (MeshPassProcessorResult& packet : stream->packets)
        {
            packet.disposition = MeshPassDisposition::Direct;
            packet.reason = MeshPassEligibilityReason::ResourceUnavailable;
            packet.groupKey.layout.primitiveDataBinding =
                PrimitiveDataBinding::PerDrawConstants;
            packet.groupKey.usesMaterialParameterTable = false;
        }
        stream->stats = {};
        for (const MeshPassProcessorResult& packet : stream->packets)
        {
            stream->stats.Record(packet);
        }
        stream->FinalizeGroups();
    }
    const RenderViewDrawPlan directOnly =
        MakeDrawPlan(classification, directPreparation, visibility);
    EXPECT_EQ(first.semanticHash, directOnly.semanticHash);
}

TEST(RenderDrawPlanValidation,
     ForwardAndDeferredSurfacePathsAreExclusiveAndPreserveVisibleDrawCounts)
{
    const RenderScene scene = MakeScene();
    const SurfacePathBindingResolver bindingResolver;
    RenderSceneDrawClassification classification;
    ASSERT_TRUE(BuildRenderSceneDrawClassification(
        scene,
        RenderSceneDrawClassificationSources{&bindingResolver},
        classification));
    ASSERT_TRUE(classification.IsValid());

    const SceneMeshPassPreparation preparation = MakePreparation(classification);
    RenderVisibilityResult visibility = MakeVisibility();
    constexpr std::array<uint8, 2> allOpaqueVisible = {1, 1};
    SetVisibility(visibility, RenderPassKind::Depth, allOpaqueVisible);
    SetVisibility(visibility, RenderPassKind::Opaque, allOpaqueVisible);
    const RenderViewDrawPlanBuildResult buildResult = BuildRenderViewDrawPlan(
        kFrameSequence, kViewOrdinal, classification, preparation, visibility);
    ASSERT_TRUE(buildResult.IsSuccess());
    const RenderViewDrawPlan& drawPlan = buildResult.plan;

    const RenderPassDrawPlan* opaque = drawPlan.FindPass(RenderPassKind::Opaque);
    const RenderPassDrawPlan* transparent =
        drawPlan.FindPass(RenderPassKind::Transparent);
    ASSERT_NE(nullptr, opaque);
    ASSERT_NE(nullptr, transparent);

    struct RouteCounts
    {
        uint32 drawCount = 0;
        std::set<PrimitiveDataIndex> primitives;
        std::set<RenderResourceHandle> materials;
    };
    RouteCounts deferred;
    RouteCounts forward;
    std::set<PrimitiveDataIndex> sourcePrimitives;
    std::set<RenderResourceHandle> sourceMaterials;
    uint32 sourceDrawCount = 0;

    const auto classify = [&](const RenderPassDrawPlan& pass)
    {
        for (const RenderPassDrawPlanEntry& entry : pass.entries)
        {
            if (!entry.passRelevant || !entry.cpuVisible)
            {
                continue;
            }

            ++sourceDrawCount;
            sourcePrimitives.insert(entry.packet.primitiveData);
            sourceMaterials.insert(entry.packet.materialKey.material);
            RouteCounts* destination = nullptr;
            switch (entry.packet.pipelineKey.surfacePathEligibility)
            {
                case SurfacePathEligibility::DeferredOpaque:
                    destination = &deferred;
                    break;
                case SurfacePathEligibility::ForwardSpecialOpaque:
                case SurfacePathEligibility::ForwardTranslucency:
                    destination = &forward;
                    break;
                case SurfacePathEligibility::Unsupported:
                    ADD_FAILURE() << "A visible draw has no legal surface path";
                    continue;
            }
            ASSERT_NE(nullptr, destination);
            ++destination->drawCount;
            destination->primitives.insert(entry.packet.primitiveData);
            destination->materials.insert(entry.packet.materialKey.material);
        }
    };
    classify(*opaque);
    classify(*transparent);

    EXPECT_EQ(2U, deferred.drawCount);
    EXPECT_EQ(2U, forward.drawCount);
    EXPECT_EQ(sourceDrawCount, deferred.drawCount + forward.drawCount);
    EXPECT_EQ(sourcePrimitives.size(),
              deferred.primitives.size() + forward.primitives.size());
    EXPECT_EQ(sourceMaterials.size(),
              deferred.materials.size() + forward.materials.size());

    std::set<PrimitiveDataIndex> overlappingPrimitives = deferred.primitives;
    for (PrimitiveDataIndex primitive : forward.primitives)
    {
        EXPECT_EQ(0U, overlappingPrimitives.count(primitive));
    }
    std::set<RenderResourceHandle> overlappingMaterials = deferred.materials;
    for (RenderResourceHandle material : forward.materials)
    {
        EXPECT_EQ(0U, overlappingMaterials.count(material));
    }
}

TEST(RenderDrawPlanValidation,
     ClassificationFreezesResourceAndMaterialBindingsBeforePlanning)
{
    const RenderScene scene = MakeScene();
    RenderSceneDrawClassification neutral;
    RenderSceneDrawClassification resolved;
    ASSERT_TRUE(BuildRenderSceneDrawClassification(scene, neutral));
    const TestClassificationBindingResolver bindingResolver;
    ASSERT_TRUE(BuildRenderSceneDrawClassification(
        scene,
        RenderSceneDrawClassificationSources{&bindingResolver},
        resolved));
    ASSERT_TRUE(resolved.IsValid());
    ASSERT_EQ(neutral.entries.size(), resolved.entries.size());
    EXPECT_NE(neutral.stats.semanticHash, resolved.stats.semanticHash);
    for (size_t index = 0; index < resolved.entries.size(); ++index)
    {
        EXPECT_EQ(neutral.entries[index].draw.packet.arguments.indexCount + 17,
                  resolved.entries[index].draw.packet.arguments.indexCount);
        EXPECT_EQ(0x9a71U,
                  resolved.entries[index]
                      .draw.packet.materialInstanceKey.textureBindingHash);
        EXPECT_TRUE(resolved.entries[index]
                        .draw.packet.materialInstanceKey
                        .parameterTableCompatible);
    }

    const SceneMeshPassPreparation resolvedPreparation =
        MakePreparation(resolved);
    const RenderVisibilityResult visibility = MakeVisibility();
    EXPECT_TRUE(BuildRenderViewDrawPlan(kFrameSequence,
                                       kViewOrdinal,
                                       resolved,
                                       resolvedPreparation,
                                       visibility)
                    .IsSuccess());

    const SceneMeshPassPreparation stalePreparation = MakePreparation(neutral);
    EXPECT_EQ(RenderDrawPlanBuildCode::ClassificationMismatch,
              BuildRenderViewDrawPlan(kFrameSequence,
                                      kViewOrdinal,
                                      resolved,
                                      stalePreparation,
                                      visibility)
                  .code);
}

TEST(RenderDrawPlanValidation,
     MissingVisibilityClassificationMismatchAndExecutionReferenceDriftFailClosed)
{
    const RenderScene scene = MakeScene();
    RenderSceneDrawClassification classification;
    ASSERT_TRUE(BuildRenderSceneDrawClassification(scene, classification));
    const SceneMeshPassPreparation preparation = MakePreparation(classification);
    const RenderVisibilityResult visibility = MakeVisibility();
    const RenderViewDrawPlan drawPlan =
        MakeDrawPlan(classification, preparation, visibility);

    RenderVisibilityResult missingVisibility = visibility;
    missingVisibility.passes[static_cast<size_t>(RenderPassKind::Opaque)]
        .sourcePacketKnown[0] = 0;
    EXPECT_EQ(RenderDrawPlanBuildCode::MissingVisibility,
              BuildRenderViewDrawPlan(kFrameSequence,
                                      kViewOrdinal,
                                      classification,
                                      preparation,
                                      missingVisibility)
                  .code);

    SceneMeshPassPreparation mismatchedClassification = preparation;
    ASSERT_FALSE(mismatchedClassification.transparent.packets.empty());
    ++mismatchedClassification.transparent.packets.front().packet.objectId;
    EXPECT_EQ(RenderDrawPlanBuildCode::ClassificationMismatch,
              BuildRenderViewDrawPlan(kFrameSequence,
                                      kViewOrdinal,
                                      classification,
                                      mismatchedClassification,
                                      visibility)
                  .code);

    SceneMeshPassPreparation unclassifiedShadow = preparation;
    ASSERT_FALSE(unclassifiedShadow.shadow.packets.empty());
    unclassifiedShadow.shadow.packets.front().classificationIndex =
        RVX_INVALID_INDEX;
    EXPECT_EQ(RenderDrawPlanBuildCode::ClassificationMismatch,
              BuildRenderViewDrawPlan(kFrameSequence,
                                      kViewOrdinal,
                                      classification,
                                      unclassifiedShadow,
                                      visibility)
                  .code);

    SceneMeshPassPreparation missingCoverage;
    EXPECT_EQ(RenderDrawPlanBuildCode::ClassificationCoverageMismatch,
              BuildRenderViewDrawPlan(kFrameSequence,
                                      kViewOrdinal,
                                      classification,
                                      missingCoverage,
                                      visibility)
                  .code);

    SceneMeshPassPreparation duplicateCoverage = preparation;
    MeshPassPacketStream duplicatedDepth;
    for (const MeshPassProcessorResult& packet :
         duplicateCoverage.depth.packets)
    {
        duplicatedDepth.Record(packet);
    }
    duplicatedDepth.Record(duplicateCoverage.depth.packets.front());
    duplicatedDepth.FinalizeGroups();
    duplicateCoverage.depth = std::move(duplicatedDepth);
    EXPECT_EQ(RenderDrawPlanBuildCode::ClassificationCoverageMismatch,
              BuildRenderViewDrawPlan(kFrameSequence,
                                      kViewOrdinal,
                                      classification,
                                      duplicateCoverage,
                                      visibility)
                  .code);

    const RenderFramePlanCompileResult direct = CompileRenderFrameExecutionPlan(
        ResolvePolicy(preparation, RenderGPUDrivenMode::ForceDisabled),
        preparation,
        drawPlan);
    ASSERT_TRUE(direct.succeeded);
    ASSERT_TRUE(ValidateRenderFrameExecutionPlanDrawParity(direct.plan, drawPlan));

    RenderFrameExecutionPlan duplicateReference = direct.plan;
    const RenderPassExecutionPlan& opaque =
        FindPass(duplicateReference, RenderPassKind::Opaque);
    ASSERT_GE(opaque.directPackets.count, 2U);
    const uint32 firstReferenceIndex = opaque.directPackets.first;
    duplicateReference.packetReferences[firstReferenceIndex + 1U] =
        duplicateReference.packetReferences[firstReferenceIndex];
    EXPECT_FALSE(ValidateRenderFrameExecutionPlanDrawParity(duplicateReference,
                                                             drawPlan));

    RenderFrameExecutionPlan driftedReference = direct.plan;
    const RenderPassExecutionPlan& transparent =
        FindPass(driftedReference, RenderPassKind::Transparent);
    ASSERT_GT(transparent.directPackets.count, 0U);
    ++driftedReference
          .packetReferences[transparent.directPackets.first]
          .sourceSignature.classificationIndex;
    EXPECT_FALSE(ValidateRenderFrameExecutionPlanDrawParity(driftedReference,
                                                             drawPlan));

    RenderFrameExecutionPlan orphanReference = direct.plan;
    orphanReference.packetReferences.push_back(
        orphanReference.packetReferences.front());
    EXPECT_FALSE(ValidateRenderFrameExecutionPlanDrawParity(orphanReference,
                                                             drawPlan));
}

TEST(RenderDrawPlanValidation, CompilationOverloadsAgreeAndRejectMismatchedDrawPlans)
{
    const RenderScene scene = MakeScene();
    RenderSceneDrawClassification classification;
    ASSERT_TRUE(BuildRenderSceneDrawClassification(scene, classification));
    const auto preparation = MakePreparation(classification);
    const auto visibility = MakeVisibility();
    const auto drawPlan = MakeDrawPlan(classification, preparation, visibility);
    const auto otherView = BuildRenderViewDrawPlan(
        kFrameSequence, kViewOrdinal + 1, classification, preparation, visibility);
    ASSERT_TRUE(otherView.IsSuccess());
    for (const auto mode : {RenderGPUDrivenMode::ForceDisabled, RenderGPUDrivenMode::ForceEnabled})
    {
        const auto resolution = ResolvePolicy(preparation, mode);
        const auto standalone = CompileRenderFrameExecutionPlan(resolution, preparation);
        ASSERT_TRUE(standalone.succeeded);
        EXPECT_EQ(standalone, CompileRenderFrameExecutionPlan(resolution, preparation, drawPlan));
        EXPECT_EQ(RenderFramePlanCompileResult{},
                  CompileRenderFrameExecutionPlan(resolution, preparation, otherView.plan));

        auto damaged = preparation;
        ++damaged.transparent.stats.inputPacketCount;
        const auto failed = CompileRenderFrameExecutionPlan(resolution, damaged);
        EXPECT_FALSE(failed.succeeded);
        EXPECT_EQ(RenderPolicyReason::InconsistentFacts, failed.reason);
        EXPECT_EQ(RenderFramePlanCompileResult{},
                  CompileRenderFrameExecutionPlan(resolution, damaged, drawPlan));

        // A corrupt late stream must not drive a giant allocation or erase the
        // standalone compiler's already validated prefix. Draw parity remains atomic.
        damaged.transparent.stats.inputPacketCount = std::numeric_limits<uint32>::max();
        const auto inflated = CompileRenderFrameExecutionPlan(resolution, damaged);
        EXPECT_EQ(failed, inflated);
        ASSERT_EQ(3u, inflated.plan.passes.size());
        ASSERT_EQ(preparation.depth.packets.size() + preparation.opaque.packets.size() +
                      preparation.shadow.packets.size(),
                  inflated.plan.packetReferences.size());
        EXPECT_EQ(RenderFramePlanCompileResult{},
                  CompileRenderFrameExecutionPlan(resolution, damaged, drawPlan));
    }
}

TEST(RenderDrawPlanValidation, SceneInstanceBatchesMatchIndependentValidationForEachStream)
{
    const RenderScene scene = MakeScene();
    RenderSceneDrawClassification classification;
    ASSERT_TRUE(BuildRenderSceneDrawClassification(scene, classification));
    const auto preparation = MakePreparation(classification);
    const auto visibility = MakeVisibility();
    const auto resolution = ResolvePolicy(preparation, RenderGPUDrivenMode::ForceDisabled);
    const auto compiled = CompileRenderFrameExecutionPlan(resolution, preparation);
    ASSERT_TRUE(compiled.succeeded);
    constexpr auto mode = RenderInstancingMode::Auto;
    const auto check = [&](const RenderFrameExecutionPlan& plan,
                           const SceneMeshPassPreparation& streams,
                           const RenderVisibilityResult& camera,
                           bool depth, bool opaque, bool shadow)
    {
        const auto scenePlans = BuildSceneRenderInstanceBatchPlans(plan, streams, camera, mode);
        EXPECT_EQ(depth && opaque && shadow, scenePlans.structurallyValid);
        const auto compare = [&](RenderPassKind pass, const RenderInstanceBatchPlan& actual,
                                 bool valid, bool expected)
        {
            const auto single = BuildDirectDrawPacketBatch(
                plan, pass, GetStream(streams, pass),
                pass == RenderPassKind::Shadow ? nullptr : &camera);
            EXPECT_EQ(expected, single.succeeded);
            EXPECT_EQ(expected, valid);
            EXPECT_EQ(expected ? RenderPolicyReason::None : RenderPolicyReason::InconsistentFacts,
                      single.reason);
            EXPECT_EQ(single.succeeded ? BuildRenderInstanceBatchPlan(single.batch, mode)
                                       : RenderInstanceBatchPlan{}, actual);
        };
        compare(RenderPassKind::Depth, scenePlans.depth, scenePlans.depthValid, depth);
        compare(RenderPassKind::Opaque, scenePlans.opaque, scenePlans.opaqueValid, opaque);
        compare(RenderPassKind::Shadow, scenePlans.shadow, scenePlans.shadowValid, shadow);
    };

    check(compiled.plan, preparation, visibility, true, true, true);
    auto damagedPlan = compiled.plan;
    ASSERT_EQ(RenderPassKind::Transparent, damagedPlan.passes.back().pass);
    ++damagedPlan.passes.back().partition.inputPacketCount;
    check(damagedPlan, preparation, visibility, false, false, false);

    auto damaged = preparation;
    ++damaged.depth.stats.inputPacketCount;
    check(compiled.plan, damaged, visibility, false, true, true);
    damaged = preparation;
    ++damaged.opaque.packets.front().classificationIndex;
    check(compiled.plan, damaged, visibility, true, false, true);
    damaged = preparation;
    ++damaged.shadow.packets.front().classificationIndex;
    check(compiled.plan, damaged, visibility, true, true, false);

    auto camera = visibility;
    camera.passes[static_cast<size_t>(RenderPassKind::Opaque)].sourcePacketKnown[0] = 0;
    check(compiled.plan, preparation, camera, true, false, true);
    camera.structurallyValid = false;
    check(compiled.plan, preparation, camera, false, false, true);
}

TEST(RenderDrawPlanValidation, DirectBatchesBelongOnlyToTheExactFrozenRecording)
{
    const RenderScene scene = MakeScene();
    RenderSceneDrawClassification classification;
    ASSERT_TRUE(BuildRenderSceneDrawClassification(scene, classification));
    auto preparation = MakePreparation(classification);
    auto visibility = MakeVisibility();
    auto compiled = CompileRenderFrameExecutionPlan(
        ResolvePolicy(preparation, RenderGPUDrivenMode::ForceDisabled), preparation);
    ASSERT_TRUE(compiled.succeeded);
    RenderPassRecordContext context;
    context.identity.frameSequence = compiled.plan.frameSequence;
    context.identity.viewOrdinal = compiled.plan.viewOrdinal;
    context.executionPlan = &compiled.plan;
    context.meshPassPreparation = &preparation;
    context.visibility = &visibility;
    RenderPassRecordResults results;
    const auto frozen = MakeRenderPassFrameSnapshot(context, results);
    const auto fetch = [&] {
        return frozen->GetFrozenDirectBatch(RenderPassKind::Opaque, frozen->view);
    };
    auto other = std::async(std::launch::async, fetch);
    const auto* opaque = fetch();
    ASSERT_NE(opaque, nullptr);
    EXPECT_EQ(opaque, other.get());
    EXPECT_TRUE(opaque->succeeded);
    EXPECT_EQ(*opaque, BuildDirectDrawPacketBatch(
        compiled.plan, RenderPassKind::Opaque, preparation.opaque, &visibility));
    const auto* depth = frozen->GetFrozenDirectBatch(RenderPassKind::Depth, frozen->view);
    ASSERT_NE(depth, nullptr);
    EXPECT_EQ(*depth, BuildDirectDrawPacketBatch(
        compiled.plan, RenderPassKind::Depth, preparation.depth, &visibility));
    EXPECT_EQ(nullptr, frozen->GetFrozenDirectBatch(RenderPassKind::Shadow, frozen->view));
    auto shadowWorker = std::async(std::launch::async, [&]
        { return frozen->GetFrozenShadowBatch(frozen->view); });
    const auto* shadow = frozen->GetFrozenShadowBatch(frozen->view);
    ASSERT_NE(shadow, nullptr);
    EXPECT_EQ(shadowWorker.get(), shadow);
    EXPECT_EQ(*shadow, BuildDirectDrawPacketBatch(
        compiled.plan, RenderPassKind::Shadow, preparation.shadow, nullptr));

    auto foreign = frozen->view;
    foreign.meshPassPreparation = &preparation;
    EXPECT_EQ(nullptr, frozen->GetFrozenDirectBatch(RenderPassKind::Opaque, foreign));
    foreign = frozen->view;
    foreign.renderVisibility = &visibility;
    EXPECT_EQ(nullptr, frozen->GetFrozenShadowBatch(foreign));
    EXPECT_EQ(nullptr, frozen->GetFrozenDirectBatch(RenderPassKind::Opaque, foreign));
    foreign = frozen->view;
    foreign.renderFrameExecutionPlan = &compiled.plan;
    EXPECT_EQ(nullptr, frozen->GetFrozenDirectBatch(RenderPassKind::Opaque, foreign));

    auto copy = std::make_unique<RenderPassFrameSnapshot>(*frozen);
    EXPECT_EQ(nullptr, copy->GetFrozenShadowBatch(copy->view));
    EXPECT_EQ(nullptr, copy->GetFrozenDirectBatch(RenderPassKind::Opaque, copy->view));
    auto assigned = std::make_unique<RenderPassFrameSnapshot>();
    *assigned = *frozen;
    EXPECT_EQ(nullptr, assigned->GetFrozenDirectBatch(RenderPassKind::Opaque, assigned->view));
    *copy = std::move(*assigned);
    ++copy->executionPlan.passes.back().partition.inputPacketCount;
    EXPECT_EQ(nullptr, copy->GetFrozenDirectBatch(RenderPassKind::Opaque, copy->view));
    EXPECT_FALSE(BuildDirectDrawPacketBatch(copy->executionPlan, RenderPassKind::Opaque,
        copy->GetMeshPassPreparation().opaque, &copy->visibility).succeeded);

    // The same identity and unchanged streams do not authorize another recording.
    ++compiled.plan.passes.back().partition.inputPacketCount;
    RenderPassRecordResults damagedResults;
    const auto damaged = MakeRenderPassFrameSnapshot(context, damagedResults);
    const auto* badShadow = damaged->GetFrozenShadowBatch(damaged->view);
    ASSERT_NE(badShadow, nullptr);
    EXPECT_FALSE(badShadow->succeeded);
    const auto* rejected = damaged->GetFrozenDirectBatch(RenderPassKind::Opaque, damaged->view);
    ASSERT_NE(rejected, nullptr);
    EXPECT_FALSE(rejected->succeeded);
    EXPECT_EQ(opaque, fetch());
    EXPECT_TRUE(opaque->succeeded);
}

TEST(RenderDrawPlanValidation, CachedFramePolicyReissuesCurrentMembersAndPreservesPriorViews)
{
    const RenderScene scene = MakeScene();
    RenderSceneDrawClassification classification;
    ASSERT_TRUE(BuildRenderSceneDrawClassification(scene, classification));
    auto preparation = MakePreparation(classification);
    auto visibility = MakeVisibility();
    FrameInstanceBatchCache cache;
    FramePolicyInput input;
    input.request.gpuDrivenMode = RenderGPUDrivenMode::ForceDisabled;
    input.viewOrdinal = kViewOrdinal;
    input.instancingMode = RenderInstancingMode::Auto;
    input.capabilities.backend = RHIBackendType::DX12;
    input.capabilities.supportsComputeVisibility = true;
    input.capabilities.supportsDescriptorResourceBindings = true;
    input.capabilities.indexedIndirectExecution.supportsCountBuffer = true;
    input.qualification.backend = input.capabilities.backend;
    input.qualification.revision = 1;
    input.qualification.passedGateMask = input.qualification.requiredGateMask;
    input.depth = {{true, true},
        {GPUCullingExecutionMode::GpuCompute, GPUCullingFallbackReason::None, true, true},
        true, true, false};
    input.opaque = input.depth;
    input.shadow = {true, true};
    input.transparent = {true, true};

    const auto check = [&](uint64 sequence, bool depthHit, bool opaqueHit, bool shadowHit)
    {
        SCOPED_TRACE(sequence);
        input.request.frameSequence = sequence;
        const auto draw = BuildRenderViewDrawPlan(
            sequence, input.viewOrdinal, classification, preparation, visibility);
        ASSERT_TRUE(draw.IsSuccess());
        const auto cold = FramePolicyCompiler::Compile(input, preparation, draw.plan, visibility);
        ASSERT_TRUE(cold.diagnostics.planAvailable);
        ASSERT_TRUE(cold.instanceBatches.structurallyValid);
        RenderSetupTiming timing;
        RenderSetupRecorder recorder(timing);
        const auto actual = FramePolicyCompiler::Compile(input, preparation, draw.plan, visibility, cache);
        EXPECT_EQ(cold.diagnostics.selectedPlan, actual.selectedPlan);
        EXPECT_EQ(cold.diagnostics.executionReport, actual.executionReport);
        const auto& plans = cache.GetPlans();
        EXPECT_EQ(cold.instanceBatches.structurallyValid, plans.structurallyValid);
        EXPECT_EQ(cold.instanceBatches.depth, plans.depth);
        EXPECT_EQ(cold.instanceBatches.opaque, plans.opaque);
        EXPECT_EQ(cold.instanceBatches.shadow, plans.shadow);
        const auto seen = [&](const char* name)
        {
            for (const auto& sample : timing.measurements)
                if (sample.name == name)
                    return true;
            return false;
        };
        EXPECT_EQ(depthHit, seen("Policy.ReuseDepthBatches"));
        EXPECT_EQ(opaqueHit, seen("Policy.ReuseOpaqueBatches"));
        EXPECT_EQ(shadowHit, seen("Policy.ReuseShadowBatches"));
        for (const auto* plan : {&plans.depth, &plans.opaque, &plans.shadow})
            for (const auto& batch : plan->batches)
                for (const auto& member : batch.members)
                {
                    EXPECT_EQ(sequence, member.packetId.frameSequence);
                    EXPECT_EQ(input.viewOrdinal, member.packetId.viewOrdinal);
                }
    };

    check(10, false, false, false);
    const SceneRenderInstanceBatchPlans previous = cache.GetPlans();
    ASSERT_FALSE(previous.opaque.batches.empty());
    ASSERT_FALSE(previous.opaque.batches.front().members.empty());
    check(11, true, true, true);
    // A new camera mask changes the selected object, but not the packet count.
    visibility.passes[static_cast<size_t>(RenderPassKind::Opaque)].cpuVisibleBySourcePacket = {0, 1};
    check(12, true, false, true);
    check(13, true, true, true);
    ++input.viewOrdinal;
    check(14, false, false, false);
    EXPECT_EQ(10u, previous.opaque.batches.front().members.front().packetId.frameSequence);
    EXPECT_EQ(kViewOrdinal, previous.opaque.batches.front().members.front().packetId.viewOrdinal);
    input.instancingMode = RenderInstancingMode::Disabled;
    check(15, false, false, false);
    check(16, true, true, true);

    // Rejection clears the cached plans, including the previously successful Shadow lane.
    const auto stale = BuildRenderViewDrawPlan(16, input.viewOrdinal, classification, preparation, visibility);
    ASSERT_TRUE(stale.IsSuccess());
    input.request.frameSequence = 17;
    const auto rejected = FramePolicyCompiler::Compile(input, preparation, stale.plan, visibility, cache);
    EXPECT_FALSE(rejected.planAvailable);
    EXPECT_FALSE(cache.GetPlans().structurallyValid);
    EXPECT_TRUE(cache.GetPlans().shadow.batches.empty());
    check(18, false, false, false);

    input.request.gpuDrivenMode = RenderGPUDrivenMode::ForceEnabled;
    check(19, false, false, false);
    check(20, false, false, true);
    EXPECT_TRUE(cache.GetPlans().depth.batches.empty());
    EXPECT_TRUE(cache.GetPlans().opaque.batches.empty());
}

TEST(RenderDrawPlanValidation, CookedRasterOrderKeepsPhysicalGroupsAndStableMembers)
{
    RenderScene scene;
    scene.AddObject(MakeObject(104, 0, 1, Vec3{0.0f, 0.0f, 1.0f}, RenderMaterialMode::Opaque, 11, 21));
    scene.AddObject(MakeObject(102, 1, 1, Vec3{0.0f, 0.0f, 1.0f}, RenderMaterialMode::Opaque, 12, 21));
    scene.AddObject(MakeObject(105, 2, 1, Vec3{0.0f, 0.0f, 1.0f}, RenderMaterialMode::Opaque, 11, 22));
    scene.AddObject(MakeObject(101, 3, 1, Vec3{0.0f, 0.0f, 1.0f}, RenderMaterialMode::Opaque, 11, 21));
    scene.AddObject(MakeObject(103, 4, 1, Vec3{0.0f, 0.0f, 1.0f}, RenderMaterialMode::Opaque, 12, 21));
    RenderSceneDrawClassification classification;
    ASSERT_TRUE(BuildRenderSceneDrawClassification(scene, classification));
    ASSERT_EQ(5u, classification.entries.size());

    enum class Order : uint8 { Asset, Cooked, EqualCooked };
    const auto prepare = [&](bool reversed, Order order)
    {
        SceneMeshPassPreparation streams;
        DepthMeshPassProcessor depth;
        OpaqueMeshPassProcessor opaque;
        ShadowMeshPassProcessor shadow;
        for (uint32 index = 0; index < classification.entries.size(); ++index)
        {
            auto source = MakeInput(classification.entries[index], index);
            const bool primaryMesh = source.packet.geometryKey.mesh.slot == 11;
            const bool primaryMaterial = source.packet.materialKey.material.slot == 21;
            source.geometryAssetId = AssetId{primaryMesh != reversed ? 100u : 200u};
            source.materialAssetId = AssetId{primaryMaterial != reversed ? 300u : 400u};
            if (order != Order::Asset)
            {
                source.geometryRasterOrderKey = primaryMesh || order == Order::EqualCooked ? 10 : 20;
                source.materialRasterOrderKey = primaryMaterial || order == Order::EqualCooked ? 30 : 40;
            }
            streams.depth.Record(depth.Process(source));
            streams.opaque.Record(opaque.Process(source));
            streams.shadow.Record(shadow.Process(source));
        }
        streams.depth.FinalizeGroups();
        streams.opaque.FinalizeGroups();
        streams.shadow.FinalizeGroups();
        return streams;
    };

    RenderVisibilityResult visibility;
    visibility.structurallyValid = true;
    visibility.evaluatedCullingMask = ~0U;
    visibility.coarseVisibleObjectMask.assign(5, 1);
    visibility.cpuVisibleObjectMask.assign(5, 1);
    const std::array<uint8, 5> allVisible = {1, 1, 1, 1, 1};
    SetVisibility(visibility, RenderPassKind::Depth, allVisible);
    SetVisibility(visibility, RenderPassKind::Opaque, allVisible);
    SetVisibility(visibility, RenderPassKind::Transparent, {});

    using Groups = std::vector<std::vector<RenderObjectId>>;
    const Groups cooked = {{101, 104}, {105}, {102, 103}};
    const Groups reversedAssets = {{102, 103}, {105}, {101, 104}};
    const Groups equalCooked = {{101, 104}, {102, 103}, {105}};
    const auto members = [](const RenderInstanceBatchPlan& plan)
    {
        Groups ordered;
        for (const auto& batch : plan.batches)
        {
            auto& group = ordered.emplace_back();
            for (const auto& member : batch.members)
                group.push_back(member.packetId.objectId);
        }
        return ordered;
    };
    const auto check = [&](bool reversed, Order order, const Groups& expected)
    {
        SCOPED_TRACE(static_cast<uint32>(order));
        SCOPED_TRACE(reversed);
        const auto streams = prepare(reversed, order);
        const auto draw = BuildRenderViewDrawPlan(kFrameSequence, kViewOrdinal, classification, streams, visibility);
        ASSERT_TRUE(draw.IsSuccess());
        const auto gpu = CompileRenderFrameExecutionPlan(
            ResolvePolicy(streams, RenderGPUDrivenMode::ForceEnabled), streams, draw.plan);
        ASSERT_TRUE(gpu.succeeded);
        const auto& gpuLane = FindPass(gpu.plan, RenderPassKind::Opaque).gpuEligiblePackets;
        ASSERT_EQ(5u, gpuLane.count);
        ASSERT_EQ(3u, streams.opaque.groups.size());
        Groups gpuMembers;
        for (const auto& group : streams.opaque.groups)
        {
            auto& ordered = gpuMembers.emplace_back();
            for (uint32 index = group.first; index < group.first + group.count; ++index)
            {
                const auto& ref = gpu.plan.packetReferences[gpuLane.first + index];
                const auto& source = streams.opaque.packets[ref.sourcePacketIndex];
                EXPECT_EQ(ref.sourcePacketIndex, streams.opaque.sortedGPUCandidatePacketIndices[index]);
                EXPECT_EQ(group.key.geometry.mesh, source.packet.geometryKey.mesh);
                EXPECT_EQ(group.key.material.material, source.packet.materialKey.material);
                ordered.push_back(ref.packetId.objectId);
            }
        }
        EXPECT_EQ(expected, gpuMembers);

        const auto direct = CompileRenderFrameExecutionPlan(
            ResolvePolicy(streams, RenderGPUDrivenMode::ForceDisabled), streams, draw.plan);
        ASSERT_TRUE(direct.succeeded);
        const auto batch = BuildDirectDrawPacketBatch(direct.plan, RenderPassKind::Opaque, streams.opaque, &visibility);
        ASSERT_TRUE(batch.succeeded);
        const auto plan = BuildRenderInstanceBatchPlan(batch.batch, RenderInstancingMode::Auto);
        ASSERT_TRUE(plan.IsComplete());
        EXPECT_EQ(2u, plan.instancedBatchCount);
        EXPECT_EQ(expected, members(plan));
        for (const auto& packet : batch.batch.packets)
        {
            const auto& source = streams.opaque.packets[packet.sourcePacketIndex];
            EXPECT_EQ(source.geometryAssetId, packet.geometryAssetId);
            EXPECT_EQ(source.materialAssetId, packet.materialAssetId);
            EXPECT_EQ(source.geometryRasterOrderKey, packet.geometryRasterOrderKey);
            EXPECT_EQ(source.materialRasterOrderKey, packet.materialRasterOrderKey);
        }
    };
    check(false, Order::Asset, cooked);
    check(true, Order::Asset, reversedAssets);
    check(false, Order::Cooked, cooked);
    check(true, Order::Cooked, cooked);
    check(false, Order::EqualCooked, equalCooked);
    check(true, Order::EqualCooked, equalCooked);

    auto streams = prepare(false, Order::EqualCooked);
    FramePolicyInput input;
    input.request.gpuDrivenMode = RenderGPUDrivenMode::ForceDisabled;
    input.viewOrdinal = kViewOrdinal;
    input.instancingMode = RenderInstancingMode::Auto;
    input.capabilities.backend = RHIBackendType::DX12;
    input.qualification.backend = input.capabilities.backend;
    input.qualification.revision = 1;
    input.depth.pass = input.opaque.pass = input.shadow = input.transparent = {true, true};
    FrameInstanceBatchCache cache;
    RenderFrameExecutionPlan prior;
    std::shared_ptr<const PreparedSceneDraws> previous;
    const auto project = [&](uint64 sequence, const Groups& expected, bool projected, bool reissueRejected)
    {
        SCOPED_TRACE(sequence);
        auto draws = previous ? std::make_shared<PreparedSceneDraws>(*previous) : std::make_shared<PreparedSceneDraws>();
        SceneRendererTestAccess::SetStreams(*draws, streams, previous != nullptr);
        draws->hasPreparedVisibility = true;
        draws->reusedCameraIndependentPackets = previous != nullptr;
        draws->visibility = visibility;
        auto draw = BuildRenderViewDrawPlan(sequence, kViewOrdinal, classification, streams, visibility);
        ASSERT_TRUE(draw.IsSuccess());
        draws->drawPlanBuildCode = draw.code;
        draws->drawPlan = std::move(draw.plan);
        input.request.frameSequence = sequence;
        const auto cold = FramePolicyCompiler::Compile(input, streams, draws->drawPlan, visibility);
        ASSERT_TRUE(cold.diagnostics.planAvailable);
        ASSERT_TRUE(cold.instanceBatches.structurallyValid);
        RenderSetupTiming timing;
        RenderSetupRecorder recorder(timing);
        auto actual = SceneRendererTestAccess::Compile(input, *draws, cache, previous, std::move(prior));
        ASSERT_TRUE(actual.planAvailable);
        const auto sampled = [&](const char* name)
        {
            return std::any_of(timing.measurements.begin(), timing.measurements.end(),
                [name](const auto& sample) { return sample.name == name; });
        };
        EXPECT_EQ(projected, sampled("Policy.ProjectCameraBatches"));
        EXPECT_EQ(reissueRejected, sampled("Policy.ReissueMissCompile"));
        EXPECT_EQ(cold.instanceBatches.opaque, cache.GetPlans().opaque);
        EXPECT_EQ(expected, members(cache.GetPlans().opaque));
        previous = std::move(draws);
        prior = std::move(actual.selectedPlan);
    };
    project(10, equalCooked, false, false);
    auto& visible = visibility.passes[static_cast<size_t>(RenderPassKind::Opaque)].cpuVisibleBySourcePacket;
    for (uint32 index = 0; index < streams.opaque.packets.size(); ++index)
        if (streams.opaque.packets[index].packet.objectId == 101)
            visible[index] = 0;
    project(11, {{102, 103}, {104}, {105}}, true, false);

    // This camera-only projection shares the prior immutable source token.
    // A changed override must still force cold ordering and invalidate the cached batch.
    for (auto& source : streams.opaque.packets)
        if (source.packet.geometryKey.mesh.slot == 12)
            source.geometryRasterOrderKey = 40;
    streams.opaque.FinalizeGroups();
    project(12, {{104}, {105}, {102, 103}}, false, true);
}

TEST(RenderDrawPlanValidation, CookedTableOrderIgnoresPhysicalBindingHashWithoutMergingBindings)
{
    RenderScene scene;
    scene.AddObject(MakeObject(104, 0, 1, Vec3{0.0f, 0.0f, 1.0f}, RenderMaterialMode::Opaque, 11, 24));
    scene.AddObject(MakeObject(102, 1, 1, Vec3{0.0f, 0.0f, 1.0f}, RenderMaterialMode::Opaque, 11, 22));
    scene.AddObject(MakeObject(103, 2, 1, Vec3{0.0f, 0.0f, 1.0f}, RenderMaterialMode::Opaque, 11, 23));
    scene.AddObject(MakeObject(101, 3, 1, Vec3{0.0f, 0.0f, 1.0f}, RenderMaterialMode::Opaque, 11, 21));
    const auto firstBinding = [](RenderObjectId id) { return id == 101 || id == 104; };
    class TableBindings final : public IRenderDrawClassificationBindingResolver
    {
    public:
        explicit TableBindings(bool reversed) : m_reversed(reversed) {}
        void Resolve(RenderDrawPacket& packet) const override
        {
            const bool first = packet.objectId == 101 || packet.objectId == 104;
            packet.materialInstanceKey.parameterTableCompatible = true;
            packet.materialInstanceKey.textureBindingHash = first != m_reversed ? 900u : 100u;
        }
    private:
        bool m_reversed;
    };
    enum class Order : uint8 { Legacy, Cooked, EqualCooked };
    const auto prepare = [](const RenderSceneDrawClassification& classification, Order order)
    {
        auto streams = MakePreparation(classification);
        for (auto& packet : streams.opaque.packets)
        {
            packet.geometryAssetId = AssetId{111u};
            packet.materialAssetId = AssetId{210u + packet.packet.materialKey.material.slot};
            if (order == Order::Cooked)
            {
                switch (packet.packet.objectId)
                {
                    case 101: packet.materialRasterOrderKey = 20; break;
                    case 104: packet.materialRasterOrderKey = 40; break;
                    default: packet.materialRasterOrderKey = 30; break;
                }
            }
            else if (order == Order::EqualCooked)
            {
                packet.materialRasterOrderKey = 30;
            }
        }
        streams.opaque.FinalizeGroups();
        return streams;
    };

    RenderVisibilityResult visibility;
    visibility.structurallyValid = true;
    visibility.evaluatedCullingMask = ~0U;
    visibility.coarseVisibleObjectMask.assign(4, 1);
    visibility.cpuVisibleObjectMask.assign(4, 1);
    const std::array<uint8, 4> allVisible = {1, 1, 1, 1};
    SetVisibility(visibility, RenderPassKind::Depth, allVisible);
    SetVisibility(visibility, RenderPassKind::Opaque, allVisible);
    SetVisibility(visibility, RenderPassKind::Transparent, {});

    FramePolicyInput input;
    input.request.gpuDrivenMode = RenderGPUDrivenMode::ForceDisabled;
    input.viewOrdinal = kViewOrdinal;
    input.instancingMode = RenderInstancingMode::Auto;
    input.capabilities.backend = RHIBackendType::DX12;
    input.qualification.backend = input.capabilities.backend;
    input.qualification.revision = 1;
    input.depth.pass = input.opaque.pass = input.shadow = input.transparent = {true, true};

    using Groups = std::vector<std::vector<RenderObjectId>>;
    const Groups firstThenSecond = {{101, 104}, {102, 103}};
    const Groups secondThenFirst = {{102, 103}, {101, 104}};
    const auto checkGroups = [&](const RenderInstanceBatchPlan& plan, bool reversed, const Groups& expected)
    {
        ASSERT_EQ(expected.size(), plan.batches.size());
        for (size_t i = 0; i < expected.size(); ++i)
        {
            const auto& group = plan.batches[i];
            ASSERT_FALSE(expected[i].empty());
            ASSERT_EQ(expected[i].size(), group.members.size());
            EXPECT_TRUE(group.key.usesMaterialParameterTable);
            EXPECT_EQ(expected[i].size() > 1u, group.instanced);
            EXPECT_EQ(firstBinding(expected[i].front()) != reversed ? 900u : 100u,
                      group.key.instanceMaterial.textureBindingHash);
            for (size_t j = 0; j < group.members.size(); ++j)
                EXPECT_EQ(expected[i][j], group.members[j].packetId.objectId);
        }
    };
    const auto compile = [&](const RenderSceneDrawClassification& classification,
                             const SceneMeshPassPreparation& streams, uint64 sequence)
    {
        input.request.frameSequence = sequence;
        const auto draw = BuildRenderViewDrawPlan(sequence, kViewOrdinal, classification, streams, visibility);
        EXPECT_TRUE(draw.IsSuccess());
        return FramePolicyCompiler::Compile(input, streams, draw.plan, visibility);
    };
    RenderSceneDrawClassification forward;
    const TableBindings originalHashes(false);
    ASSERT_TRUE(BuildRenderSceneDrawClassification(
        scene, RenderSceneDrawClassificationSources{&originalHashes}, forward));
    RenderSceneDrawClassification reversed;
    const TableBindings reversedHashes(true);
    ASSERT_TRUE(BuildRenderSceneDrawClassification(
        scene, RenderSceneDrawClassificationSources{&reversedHashes}, reversed));
    const auto gpuMembers = [](const MeshPassPacketStream& stream)
    {
        Groups ordered;
        for (const auto& range : stream.groups)
        {
            EXPECT_TRUE(range.key.usesMaterialParameterTable);
            auto& group = ordered.emplace_back();
            for (uint32 i = range.first; i < range.first + range.count; ++i)
                group.push_back(stream.sortedGPUCandidates[i].packet.objectId);
        }
        return ordered;
    };
    for (const auto order : {Order::Legacy, Order::Cooked, Order::EqualCooked})
    {
        SCOPED_TRACE(static_cast<uint32>(order));
        const auto aStreams = prepare(forward, order);
        const auto bStreams = prepare(reversed, order);
        const auto& aExpected = order == Order::Legacy ? secondThenFirst : firstThenSecond;
        EXPECT_EQ(aExpected, gpuMembers(aStreams.opaque));
        EXPECT_EQ(firstThenSecond, gpuMembers(bStreams.opaque));
        const auto a = compile(forward, aStreams, 10);
        const auto b = compile(reversed, bStreams, 10);
        ASSERT_TRUE(a.instanceBatches.structurallyValid);
        ASSERT_TRUE(b.instanceBatches.structurallyValid);
        checkGroups(a.instanceBatches.opaque, false, aExpected);
        checkGroups(b.instanceBatches.opaque, true, firstThenSecond);
    }

    const auto streams = prepare(reversed, Order::Cooked);
    FrameInstanceBatchCache cache;
    auto original = std::make_shared<PreparedSceneDraws>();
    SceneRendererTestAccess::SetStreams(*original, streams);
    original->hasPreparedVisibility = true;
    original->visibility = visibility;
    auto draw = BuildRenderViewDrawPlan(10, kViewOrdinal, reversed, streams, visibility);
    ASSERT_TRUE(draw.IsSuccess());
    original->drawPlanBuildCode = draw.code;
    original->drawPlan = std::move(draw.plan);
    input.request.frameSequence = 10;
    auto prior = SceneRendererTestAccess::Compile(input, *original, cache, nullptr, {});
    ASSERT_TRUE(prior.planAvailable);
    checkGroups(cache.GetPlans().opaque, true, firstThenSecond);

    // Removing the first packet in the first batch changes its cooked material
    // order key. The physical binding hashes still order the groups as before.
    auto& visible = visibility.passes[static_cast<size_t>(RenderPassKind::Opaque)].cpuVisibleBySourcePacket;
    for (uint32 i = 0; i < streams.opaque.packets.size(); ++i)
        if (streams.opaque.packets[i].packet.objectId == 101)
            visible[i] = 0;
    auto projected = *original;
    SceneRendererTestAccess::SetStreams(projected, streams, true);
    projected.reusedCameraIndependentPackets = true;
    projected.visibility = visibility;
    draw = BuildRenderViewDrawPlan(11, kViewOrdinal, reversed, streams, visibility);
    ASSERT_TRUE(draw.IsSuccess());
    projected.drawPlanBuildCode = draw.code;
    projected.drawPlan = std::move(draw.plan);
    input.request.frameSequence = 11;
    const auto cold = FramePolicyCompiler::Compile(input, streams, projected.drawPlan, visibility);
    ASSERT_TRUE(cold.instanceBatches.structurallyValid);
    RenderSetupTiming timing;
    RenderSetupRecorder recorder(timing);
    const auto actual = SceneRendererTestAccess::Compile(input, projected, cache, original, std::move(prior.selectedPlan));
    ASSERT_TRUE(actual.planAvailable);
    EXPECT_TRUE(std::any_of(timing.measurements.begin(), timing.measurements.end(),
        [](const auto& sample) { return sample.name == "Policy.ProjectCameraBatches"; }));
    EXPECT_EQ(cold.instanceBatches.opaque, cache.GetPlans().opaque);
    checkGroups(cache.GetPlans().opaque, true, {{102, 103}, {104}});
}

TEST(RenderDrawPlanValidation, StaticDirectReissueMatchesColdCompilationAndRejectsStaleInputs)
{
    RenderSceneDrawClassification classification;
    const auto scene = MakeScene();
    ASSERT_TRUE(BuildRenderSceneDrawClassification(scene, classification));
    auto streams = MakePreparation(classification);
    // Exercise both a disabled pass and a mixed pass whose first source is
    // skipped. Lane order must be derived from the streams in either case.
    ASSERT_GE(streams.shadow.packets.size(), 2u);
    streams.shadow.packets.front().disposition = MeshPassDisposition::Skip;
    streams.shadow.packets.front().reason = MeshPassEligibilityReason::PassIrrelevant;
    streams.shadow.stats = {};
    for (const auto& packet : streams.shadow.packets)
        streams.shadow.stats.Record(packet);
    streams.shadow.FinalizeGroups();
    FramePolicyInput input;
    input.request.gpuDrivenMode = RenderGPUDrivenMode::ForceDisabled;
    input.instancingMode = RenderInstancingMode::Auto;
    input.viewOrdinal = kViewOrdinal;
    input.capabilities.backend = RHIBackendType::DX12;
    input.qualification.backend = input.capabilities.backend;
    input.qualification.revision = 1;
    input.depth.pass = input.opaque.pass = input.transparent = {true, true};
    input.shadow = {false, true}; // Include a complete skipped lane in every reissue.

    FrameInstanceBatchCache cache;
    std::shared_ptr<const PreparedSceneDraws> previous;
    RenderFrameExecutionPlan plan;
    auto visibility = MakeVisibility();
    bool cameraOnly = false;
    const auto check = [&](uint64 sequence, bool reused, bool replaceStreams,
                           bool expectAttempt, bool expectHit, bool allowBatchHit = true)
    {
        SCOPED_TRACE(sequence);
        input.request.frameSequence = sequence;
        auto current = previous ? std::make_shared<PreparedSceneDraws>(*previous)
                                : std::make_shared<PreparedSceneDraws>();
        if (!previous || replaceStreams || cameraOnly)
            SceneRendererTestAccess::SetStreams(*current, streams, cameraOnly);
        current->reusedCameraIndependentPackets = cameraOnly;
        current->hasPreparedVisibility = true;
        current->reusedStaticPreparation = reused;
        current->visibility = visibility;
        auto draw = BuildRenderViewDrawPlan(sequence, input.viewOrdinal,
            classification, current->GetMeshPassPreparation(), current->visibility);
        ASSERT_TRUE(draw.IsSuccess());
        current->drawPlanBuildCode = draw.code;
        current->drawPlan = std::move(draw.plan);
        const auto cold = FramePolicyCompiler::Compile(input, streams,
            current->drawPlan, current->visibility);
        ASSERT_TRUE(cold.diagnostics.planAvailable);
        ASSERT_TRUE(cold.instanceBatches.structurallyValid);
        const auto* storage = plan.packetReferences.data();
        const auto priorSnapshot = plan;
        RenderSetupTiming timing;
        RenderSetupRecorder recorder(timing);
        auto actual = SceneRendererTestAccess::Compile(input, *current, cache, previous, std::move(plan));
        const auto seen = [&](const char* name)
        {
            return std::any_of(timing.measurements.begin(), timing.measurements.end(),
                [name](const auto& sample) { return sample.name == name; });
        };
        EXPECT_EQ(expectAttempt, seen("Policy.TryReissueDirectPlan"));
        EXPECT_EQ(expectAttempt && !expectHit, seen("Policy.ReissueMissCompile"));
        EXPECT_EQ(!expectAttempt, seen("Policy.CompileFreshPlan"));
        EXPECT_EQ(expectHit && allowBatchHit, seen("Policy.ReissueInstanceBatches"));
        EXPECT_EQ(!(expectHit && allowBatchHit), seen("Policy.RebuildInstanceBatches"));
        EXPECT_EQ(cameraOnly && expectHit && !allowBatchHit, seen("Policy.ProjectCameraBatches"));
        ASSERT_TRUE(actual.planAvailable);
        EXPECT_EQ(cold.diagnostics.selectedPlan, actual.selectedPlan);
        EXPECT_EQ(cold.diagnostics.executionReport, actual.executionReport);
        EXPECT_EQ(sequence, actual.measurement.frameSequence);
        EXPECT_EQ(current->drawPlan.semanticHash, actual.measurement.drawPlanHash);
        EXPECT_EQ(cold.instanceBatches.opaque, cache.GetPlans().opaque);
        EXPECT_EQ(cold.instanceBatches.depth, cache.GetPlans().depth);
        EXPECT_EQ(cold.instanceBatches.shadow, cache.GetPlans().shadow);
        SceneRendererTestAccess::CheckDirectIds(cache, sequence, input.viewOrdinal);
        if (expectHit)
        {
            EXPECT_EQ(storage, actual.selectedPlan.packetReferences.data());
            for (const auto& ref : priorSnapshot.packetReferences)
                EXPECT_EQ(sequence - 1, ref.packetId.frameSequence);
        }
        for (const auto& ref : actual.selectedPlan.packetReferences)
        {
            EXPECT_EQ(sequence, ref.packetId.frameSequence);
            EXPECT_EQ(input.viewOrdinal, ref.packetId.viewOrdinal);
        }
        previous = std::move(current);
        plan = std::move(actual.selectedPlan);
    };
    check(10, false, false, false, false);
    check(11, true, false, true, true);
    check(12, true, true, false, false);
    check(13, false, false, false, false);
    check(15, true, false, true, false);
    ++input.viewOrdinal;
    check(16, true, false, true, false);
    input.shadow.requested = true;
    check(17, true, false, true, false);
    input.instancingMode = RenderInstancingMode::Disabled;
    check(18, true, false, false, false);
    check(19, true, false, true, true);
    ASSERT_FALSE(plan.packetReferences.empty());
    ++plan.packetReferences.back().sourceSignature.packet.objectId;
    check(20, true, false, true, false);
    ++input.capabilities.maxDescriptorSets;
    check(21, true, false, true, false);
    cache.Clear();
    check(22, true, false, false, false);
    ++input.qualification.revision;
    check(23, true, false, true, false);
    input.request.gpuDrivenMode = RenderGPUDrivenMode::Auto;
    check(24, true, false, true, false);
    input.request.gpuDrivenMode = RenderGPUDrivenMode::ForceDisabled;
    check(25, true, false, true, false);
    ASSERT_EQ(plan.passes.size(), 4u);
    ASSERT_EQ(plan.passes.back().pass, RenderPassKind::Transparent);
    ASSERT_GE(plan.passes.back().directPackets.count, 2u);
    const auto transparent = plan.passes.back().directPackets.first;
    std::swap(plan.packetReferences[transparent], plan.packetReferences[transparent + 1]);
    check(26, true, false, true, false);
    ++plan.packetReferences[transparent].sourceSignature.groupKey.firstIndex;
    check(27, true, false, true, false);
    auto& layout = plan.packetReferences[transparent].sourceSignature.directLayout;
    layout.primitiveDataBinding = layout.primitiveDataBinding == PrimitiveDataBinding::InstanceBuffer
        ? PrimitiveDataBinding::PerDrawConstants : PrimitiveDataBinding::InstanceBuffer;
    check(28, true, false, true, false);
    plan.packetReferences[transparent].sourceSignature.reason = MeshPassEligibilityReason::None;
    check(29, true, false, true, false);
    ASSERT_GT(plan.passes[2].directPackets.count, 0u);
    ASSERT_GT(plan.passes[2].skippedPackets.count, 0u);
    std::swap(plan.packetReferences[plan.passes[2].directPackets.first],
              plan.packetReferences[plan.passes[2].skippedPackets.first]);
    check(30, true, false, true, false);
    input.shadow.requested = false;
    check(31, true, false, true, false);
    ASSERT_GE(plan.passes[2].skippedPackets.count, 2u);
    const auto skipped = plan.passes[2].skippedPackets.first;
    std::swap(plan.packetReferences[skipped], plan.packetReferences[skipped + 1]);
    check(32, true, false, true, false);
    check(33, true, false, true, true);

    // A same-count camera change may keep the execution partition but must
    // rebuild the visible subsequence. Keep the old graph's member IDs intact.
    const auto old = cache.GetPlans();
    auto& opaque = visibility.passes[static_cast<size_t>(RenderPassKind::Opaque)];
    opaque.cpuVisibleBySourcePacket = {0, 1};
    check(34, true, false, true, true, false);
    check(35, true, false, true, true);
    ASSERT_FALSE(old.opaque.batches.empty());
    ASSERT_FALSE(old.opaque.batches.front().members.empty());
    EXPECT_EQ(33u, old.opaque.batches.front().members.front().packetId.frameSequence);
    ++visibility.diagnostics.invalidBoundsCount;
    check(36, true, false, true, true, false);
    visibility.cpuVisibleObjectMask[0] = 0;
    check(37, true, false, true, true, false);
    // Even two identical truncated masks are ineligible. The ordinary path
    // treats missing visibility bits as invisible, so compare to it exactly.
    opaque.cpuVisibleBySourcePacket.resize(1);
    check(38, true, false, true, true, false);
    check(39, true, false, true, true, false);
    opaque.cpuVisibleBySourcePacket = {0, 0};
    check(40, true, false, true, true, false);
    check(41, true, false, true, true);
    EXPECT_TRUE(cache.GetPlans().opaque.batches.empty());
    // A public, independently prepared batch cannot seed the private fast path.
    cache.Prepare(plan, streams, visibility, input.instancingMode);
    check(42, true, false, true, true, false);
    check(43, true, false, true, true);

    // Freeze a new source, then vary depths and the visible subset without
    // changing the source order. Compare every result to cold compilation.
    input.instancingMode = RenderInstancingMode::Auto;
    input.shadow.requested = true;
    visibility.passes[static_cast<size_t>(RenderPassKind::Depth)].coarseCandidateIndices = {4, 5};
    opaque.coarseCandidateIndices = {6, 7};
    check(44, false, true, false, false);
    cameraOnly = true;
    for (auto* stream : {&streams.depth, &streams.opaque, &streams.transparent})
    {
        for (auto& packet : stream->packets)
            packet.viewDepth += 2.0f;
        stream->FinalizeGroups();
    }
    // The prior forced-Direct view was finalized with zero GPU work. The
    // projected view counts both coarse streams before policy selection.
    visibility.diagnostics.gpuDeferredCandidateCount = 4;
    check(45, false, false, true, true);
    opaque.cpuVisibleBySourcePacket = {1, 1};
    check(46, false, false, true, true, false);
    opaque.cpuVisibleBySourcePacket = {0, 1};
    check(47, false, false, true, true, false);
    opaque.cpuVisibleBySourcePacket = {1, 0};
    check(48, false, false, true, true, false);
    plan.packetReferences.front().sourceSignature.viewDepth += 1.0f;
    check(49, false, false, true, false);

    // Freeze a finalized view, then change transparent order without
    // changing any raster members. Its packet identities must still advance.
    visibility.diagnostics.gpuDeferredCandidateCount = 0;
    check(50, false, false, true, true, false);
    auto& sorted = streams.transparent.packets;
    ASSERT_EQ(sorted.size(), 2u);
    std::swap(sorted[0], sorted[1]);
    sorted[0].sourceOrdinal = 0;
    sorted[1].sourceOrdinal = 1;
    sorted[0].viewDepth = 4.0f;
    sorted[1].viewDepth = 1.0f;
    streams.transparent.FinalizeGroups();
    visibility.diagnostics.gpuDeferredCandidateCount = 4;
    check(51, false, false, true, true);
    visibility.diagnostics.gpuDeferredCandidateCount = 0;
    check(52, false, false, true, true, false);
    visibility.diagnostics.gpuDeferredCandidateCount = 3;
    check(53, false, false, true, true, false);
}

TEST(RenderDrawPlanValidation, EmptySceneBuildsAValidZeroWorkPlan)
{
    const RenderScene emptyScene;
    RenderSceneDrawClassification classification;
    ASSERT_TRUE(BuildRenderSceneDrawClassification(emptyScene, classification));
    ASSERT_TRUE(classification.IsValid());
    EXPECT_TRUE(classification.entries.empty());

    SceneMeshPassPreparation preparation;
    RenderVisibilityResult visibility;
    visibility.structurallyValid = true;
    const RenderViewDrawPlanBuildResult result = BuildRenderViewDrawPlan(
        kFrameSequence,
        kViewOrdinal,
        classification,
        preparation,
        visibility);
    ASSERT_TRUE(result.IsSuccess());
    for (const RenderPassDrawPlan& pass : result.plan.passes)
    {
        EXPECT_TRUE(pass.entries.empty());
        EXPECT_EQ(0U, pass.stats.inputPacketCount);
        EXPECT_EQ(0U, pass.stats.visiblePacketCount);
    }
}
