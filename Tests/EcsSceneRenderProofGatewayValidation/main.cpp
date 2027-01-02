#include "EcsSceneRenderProofGateway.h"

#include "RenderExtraction/EcsFrozenSceneBridge.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <unordered_map>

namespace
{
using namespace RVX;
using namespace RVX::SceneECS;
using namespace RVX::ResourceSceneAdapters;

struct Resolver
{
    std::unordered_map<uint64, RenderResourceHandle> handles;
};

constexpr uint8 FEATURE_PARTICLE = 1U << 0U;
constexpr uint8 FEATURE_WATER = 1U << 1U;
constexpr uint8 FEATURE_TERRAIN = 1U << 2U;
constexpr uint8 FEATURE_PROBE = 1U << 3U;

[[nodiscard]] RenderResourceHandle ResolveAsset(
    void* context, AssetId id, RenderResourceKind) noexcept
{
    const auto* resolver = static_cast<const Resolver*>(context);
    if (resolver == nullptr)
    {
        return {};
    }
    const auto found = resolver->handles.find(id.value);
    return found != resolver->handles.end() ? found->second : RenderResourceHandle{};
}

[[nodiscard]] Mat4 Translation(float32 x)
{
    Mat4 matrix{1.0f};
    matrix[3].x = x;
    return matrix;
}

[[nodiscard]] FrozenSceneObjectId Id(ECS::SceneRuntimeId runtime,
                                     ECS::EntityHandle entity,
                                     FrozenSceneObjectType type,
                                     uint32 slot = 0)
{
    return MakeFrozenSceneObjectId(runtime, entity, type, slot);
}

[[nodiscard]] RenderFeatureSourceIdentity FeatureSource(
    ECS::SceneRuntimeId runtime,
    ECS::EntityHandle entity)
{
    return {
        .sceneRuntimeId = runtime.GetValue(),
        .entitySlot = entity.GetIndex(),
        .entityGeneration = entity.GetGeneration(),
    };
}

[[nodiscard]] WaterRenderSnapshotItem MakeReadyWaterSnapshot()
{
    WaterRenderSnapshotItem item;
    item.payloadStatus = WaterRenderSnapshotPayloadStatus::Ready;
    // The bridge replaces this transport identity with the generation-qualified
    // RenderScene object id. A non-zero value is nevertheless required while
    // validating the sealed producer packet.
    item.componentId = 1;
    item.surfaceAssetId = {.value = 101};
    item.materialAssetId = {.value = 201};
    item.worldBounds = AABB({-5.8f, -4.8f, -5.8f}, {5.8f, 0.8f, 5.8f});
    item.size = {10.0f, 10.0f};
    item.depth = 4.0f;
    item.gerstnerWaves.waveCount = 1;
    item.gerstnerWaves.waves[0] = {
        .direction = {1.0f, 0.0f},
        .amplitude = 0.5f,
        .wavelength = 8.0f,
        .steepness = 0.4f,
        .speed = 1.0f,
        .phaseOffsetRadians = 0.0f,
    };
    EXPECT_TRUE(CanonicalizeWaterGerstnerWaveSet(item.gerstnerWaves));
    item.shallowColor = {0.02f, 0.24f, 0.30f};
    item.deepColor = {0.005f, 0.04f, 0.10f};
    item.foamColor = {0.92f, 0.96f, 1.0f};
    item.absorptionCoefficient = {0.15f, 0.06f, 0.02f};
    item.transparency = 0.72f;
    item.reflectionStrength = 0.65f;
    item.refractionStrength = 0.08f;
    item.roughness = 0.08f;
    item.normalScale = 1.0f;
    item.foamIntensity = 1.0f;
    item.foamCrestThreshold = 0.62f;
    item.reflectionEnabled = true;
    item.refractionEnabled = true;
    item.foamEnabled = true;
    item.contentHash = item.ComputeContentHash();
    return item;
}

[[nodiscard]] EcsFrozenSceneBridgeOutput MakeOutput(
    ECS::SceneRuntimeId runtime,
    uint64 snapshotRevision,
    uint64 visibilityVersion,
    bool includeMesh = true,
    uint32 meshEntityIndex = 11,
    uint8 featureMask = 0,
    uint32 featureEntityIndex = 51,
    uint32 featureEntityGeneration = 4,
    bool includeSkybox = false,
    uint64 skyboxWriteVersion = 0,
    uint32 skyboxEntityIndex = 31,
    uint32 skyboxEntityGeneration = 3,
    uint32 meshCount = 1,
    uint32 meshEntityGeneration = 3)
{
    FrozenSceneSnapshot snapshot;
    snapshot.sceneRuntimeId = runtime;
    snapshot.revision = snapshotRevision;
    snapshot.structuralJournalSequence = snapshotRevision;
    snapshot.renderWorldTransformWriteVersion = snapshotRevision;

    const ECS::EntityHandle cameraEntity = ECS::EntityHandle::Create(1, 1);
    FrozenSceneCamera camera;
    camera.id = Id(runtime, cameraEntity, FrozenSceneObjectType::Camera);
    camera.source.nearPlane = 0.1f;
    camera.source.farPlane = 100.0f;
    camera.source.aspectRatio = 1.0f;
    camera.source.normalizedViewport = {0.0f, 0.0f, 1.0f, 1.0f};
    camera.worldTransform = Translation(0.0f);
    snapshot.cameras.push_back(camera);
    snapshot.selectedCamera = camera.id;

    for (uint32 meshIndex = 0; includeMesh && meshIndex < meshCount; ++meshIndex)
    {
        const ECS::EntityHandle meshEntity =
            ECS::EntityHandle::Create(meshEntityIndex + meshIndex, meshEntityGeneration);
        FrozenSceneMesh mesh;
        mesh.id = Id(runtime, meshEntity, FrozenSceneObjectType::Mesh);
        mesh.sourceEntity = meshEntity;
        mesh.source.meshAssetId = {.value = 101};
        mesh.source.submeshCount = 1;
        mesh.visibility.visible = true;
        mesh.visibilityWriteVersion = visibilityVersion;
        mesh.bounds.extents = {1.0f, 1.0f, 1.0f};
        mesh.worldTransform = Translation(4.0f);
        mesh.previousSimulationWorldTransform = Translation(3.0f);
        mesh.transformSourceRevision = snapshotRevision;
        mesh.previousSimulationSourceRevision = snapshotRevision;
        mesh.materialSlotsSource.count = 1;
        mesh.materialSlotsSource.values[0].materialAssetId = {.value = 201};
        mesh.materialSlots.push_back({
            .id = Id(runtime, meshEntity, FrozenSceneObjectType::MaterialSlot),
            .source = mesh.materialSlotsSource.values[0],
        });
        snapshot.meshes.push_back(std::move(mesh));
    }

    const ECS::EntityHandle featureEntity = ECS::EntityHandle::Create(
        featureEntityIndex, featureEntityGeneration);
    // These fixtures re-emit an unchanged feature payload while the enclosing
    // Scene snapshot revision advances. Preserve the feature's own capture and
    // configuration revisions so the extraction delta remains a removal-only
    // update when a sibling feature disappears.
    constexpr uint64 featureCaptureSequence = 1;
    constexpr uint64 featureConfigurationRevision = 1;
    if ((featureMask & FEATURE_PARTICLE) != 0)
    {
        FrozenSceneParticle particle;
        particle.id = Id(runtime, featureEntity, FrozenSceneObjectType::Particle);
        particle.sourceEntity = featureEntity;
        particle.payloadRevision = featureConfigurationRevision;
        particle.state.header.captureSequence = featureCaptureSequence;
        particle.state.header.configurationRevision = particle.payloadRevision;
        particle.state.header.source = FeatureSource(runtime, featureEntity);
        snapshot.particles.push_back(std::move(particle));
    }
    if ((featureMask & FEATURE_WATER) != 0)
    {
        FrozenSceneWater water;
        water.id = Id(runtime, featureEntity, FrozenSceneObjectType::Water);
        water.sourceEntity = featureEntity;
        water.payloadRevision = featureConfigurationRevision;
        water.state = MakeReadyWaterSnapshot();
        water.state.header.captureSequence = featureCaptureSequence;
        water.state.header.configurationRevision = water.payloadRevision;
        water.state.header.source = FeatureSource(runtime, featureEntity);
        snapshot.water.push_back(std::move(water));
    }
    if ((featureMask & FEATURE_TERRAIN) != 0)
    {
        FrozenSceneTerrain terrain;
        terrain.id = Id(runtime, featureEntity, FrozenSceneObjectType::Terrain);
        terrain.sourceEntity = featureEntity;
        terrain.payloadRevision = featureConfigurationRevision;
        terrain.state.header.captureSequence = featureCaptureSequence;
        terrain.state.header.configurationRevision = terrain.payloadRevision;
        terrain.state.header.source = FeatureSource(runtime, featureEntity);
        snapshot.terrain.push_back(std::move(terrain));
    }
    if ((featureMask & FEATURE_PROBE) != 0)
    {
        FrozenSceneReflectionProbe probe;
        probe.id = Id(runtime, featureEntity, FrozenSceneObjectType::Probe);
        probe.sourceEntity = featureEntity;
        probe.visibility.visible = true;
        probe.worldTransform = Translation(2.0f);
        snapshot.reflectionProbes.push_back(probe);
    }
    if (includeSkybox)
    {
        const ECS::EntityHandle skyboxEntity = ECS::EntityHandle::Create(
            skyboxEntityIndex, skyboxEntityGeneration);
        FrozenSceneSkybox skybox;
        skybox.id = Id(runtime, skyboxEntity, FrozenSceneObjectType::Skybox);
        skybox.sourceEntity = skyboxEntity;
        skybox.source.mode = SkyboxMode::SolidColor;
        skybox.source.contributesToLighting = false;
        skybox.skyboxWriteVersion = skyboxWriteVersion;
        snapshot.skyboxes.push_back(std::move(skybox));
    }

    EcsFrozenSceneBridgeOutput output;
    EXPECT_TRUE(EcsFrozenSceneBridge{}.Build(snapshot, output));
    return output;
}

[[nodiscard]] EcsFrameExtractionInput Input(Resolver& resolver, uint64 sequence)
{
    EcsFrameExtractionInput input;
    input.sequence = sequence;
    input.worldRevision = 1;
    input.temporalEpoch = 1;
    input.viewFamilyId = 1;
    input.surfaceGeneration = 1;
    input.configurationRevision = 1;
    input.formatRevision = 1;
    input.simulationTick = sequence - 1;
    input.deterministicSeed =
        (0xd3a2646cU ^ static_cast<uint32>(sequence)) | 1U;
    input.outputWidth = 640;
    input.outputHeight = 480;
    input.deltaTime = 1.0f / 60.0f;
    input.assetResolver = {.context = &resolver, .resolve = &ResolveAsset};
    return input;
}

[[nodiscard]] EcsRenderSceneRetirementResolution ExtractAndResolve(
    EcsFrameExtractor& extractor,
    EcsSceneRenderProofGateway& gateway,
    Resolver& resolver,
    const EcsFrozenSceneBridgeOutput& output,
    uint64 sequence,
    EcsFramePublicationDisposition disposition,
    EcsSceneRenderPublicationProgress progress)
{
    EcsFrameExtractionResult extraction = extractor.Extract(Input(resolver, sequence), output);
    EXPECT_TRUE(extraction.IsComplete());
    EXPECT_TRUE(gateway.ObserveExtractionCandidate(output, extraction));
    const EcsRenderSceneRetirementResolution resolution =
        extractor.ResolveLastPublication(disposition);
    EXPECT_TRUE(gateway.ResolveObservedCandidate(disposition, resolution, progress));
    return resolution;
}

[[nodiscard]] EcsSceneAssetRetirementRequest RetirementRequest(
    ECS::SceneRuntimeId runtime,
    ECS::EntityHandle member)
{
    return {.sceneRuntimeId = runtime, .rootEntity = member, .members = {member}};
}

[[nodiscard]] std::vector<EcsSceneAssetRenderableVisibilityVersion> Versions(
    ECS::EntityHandle entity,
    uint64 version)
{
    return {{.entity = entity, .entityVisibilityWriteVersion = version}};
}
} // namespace

TEST(EcsSceneRenderProofGatewayValidation,
     MinimumResidentReceiptRequiresExactVisibleVersionAndCompletedPresentation)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{401};
    const ECS::EntityHandle meshEntity = ECS::EntityHandle::Create(11, 3);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);

    const EcsFrozenSceneBridgeOutput first = MakeOutput(runtime, 1, 77);
    const auto firstVersions = Versions(meshEntity, 77);
    ASSERT_FALSE(gateway.BuildMinimumResidentPresentationReceipt(
                     runtime, meshEntity, firstVersions)
                     .has_value());
    static_cast<void>(ExtractAndResolve(extractor,
                                        gateway,
                                        resolver,
                                        first,
                                        1,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 1,
                                         .presentedFrameSequence = 1}));

    const auto receipt = gateway.BuildMinimumResidentPresentationReceipt(
        runtime, meshEntity, firstVersions);
    ASSERT_TRUE(receipt.has_value());
    EXPECT_EQ(receipt->frozenSourceSnapshotRevision, 1U);
    EXPECT_EQ(receipt->renderSceneRevision, 1U);
    EXPECT_EQ(receipt->carryingPresentedFrameSequence, 1U);
    const auto mismatchedVersions = Versions(meshEntity, 78);
    EXPECT_FALSE(gateway.BuildMinimumResidentPresentationReceipt(
                     runtime, meshEntity, mismatchedVersions)
                     .has_value());

    EcsFrozenSceneBridgeOutput second = MakeOutput(runtime, 2, 88);
    second.renderProxies.primitives.front().worldMatrix[3].x += 1.0f;
    static_cast<void>(ExtractAndResolve(
        extractor,
        gateway,
        resolver,
        second,
        2,
        EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 2}));
    const auto sceneOnlyVersions = Versions(meshEntity, 88);
    EXPECT_FALSE(gateway.BuildMinimumResidentPresentationReceipt(
                     runtime, meshEntity, sceneOnlyVersions)
                     .has_value());
}

TEST(EcsSceneRenderProofGatewayValidation,
     ObserveAndResolveRejectForeignStaleAndFabricatedCandidateProofs)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{406};
    EcsFrameExtractor extractor;
    EcsFrameExtractor foreignExtractor;
    EcsSceneRenderProofGateway gateway(extractor);
    const EcsFrozenSceneBridgeOutput source = MakeOutput(runtime, 1, 7);

    EcsFrameExtractionResult candidate =
        extractor.Extract(Input(resolver, 1), source);
    EcsFrameExtractionResult foreign =
        foreignExtractor.Extract(Input(resolver, 1), source);
    ASSERT_TRUE(candidate.IsComplete());
    ASSERT_TRUE(foreign.IsComplete());
    EXPECT_NE(candidate.candidateIdentity, foreign.candidateIdentity);

    EcsFrozenSceneBridgeOutput staleSource = source;
    ++staleSource.snapshotRevision;
    ++staleSource.renderProxies.metadata.sequence;
    EXPECT_FALSE(gateway.ObserveExtractionCandidate(staleSource, candidate));
    EXPECT_FALSE(gateway.ObserveExtractionCandidate(source, foreign));
    EXPECT_TRUE(gateway.ObserveExtractionCandidate(source, candidate));

    EcsRenderSceneRetirementResolution unresolvedFabrication;
    unresolvedFabrication.candidateIdentity = candidate.candidateIdentity;
    unresolvedFabrication.disposition = EcsFramePublicationDisposition::Accepted;
    unresolvedFabrication.resolvedCandidate = true;
    EXPECT_FALSE(gateway.ResolveObservedCandidate(
        EcsFramePublicationDisposition::Accepted,
        unresolvedFabrication,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1}));

    const EcsRenderSceneRetirementResolution accepted =
        extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    EcsRenderSceneRetirementResolution fabricated = accepted;
    fabricated.candidateIdentity = foreign.candidateIdentity;
    EXPECT_FALSE(gateway.ResolveObservedCandidate(
        EcsFramePublicationDisposition::Accepted,
        fabricated,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1}));
    EXPECT_TRUE(gateway.ResolveObservedCandidate(
        EcsFramePublicationDisposition::Accepted,
        accepted,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1}));

    const EcsFrozenSceneBridgeOutput rejectedSource = MakeOutput(runtime, 2, 8);
    EcsFrameExtractionResult rejected =
        extractor.Extract(Input(resolver, 2), rejectedSource);
    ASSERT_TRUE(rejected.IsComplete());
    ASSERT_TRUE(gateway.ObserveExtractionCandidate(rejectedSource, rejected));
    const EcsRenderSceneRetirementResolution notAccepted =
        extractor.ResolveLastPublication(EcsFramePublicationDisposition::NotAccepted);
    EcsRenderSceneRetirementResolution mutatedDisposition = notAccepted;
    mutatedDisposition.disposition = EcsFramePublicationDisposition::Accepted;
    EXPECT_FALSE(gateway.ResolveObservedCandidate(
        EcsFramePublicationDisposition::Accepted,
        notAccepted,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 2}));
    EXPECT_FALSE(gateway.ResolveObservedCandidate(
        EcsFramePublicationDisposition::Accepted,
        mutatedDisposition,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 2}));
    EXPECT_TRUE(gateway.ResolveObservedCandidate(
        EcsFramePublicationDisposition::NotAccepted,
        notAccepted,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 2}));
}

TEST(EcsSceneRenderProofGatewayValidation,
     ObservationRejectsRepeatedPrimitiveOwnershipAndAllowsIndependentChannels)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{407};
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    const auto source = MakeOutput(runtime, 1, 77, true, 11,
                                   FEATURE_PARTICLE | FEATURE_WATER, 11, 3,
                                   false, 0, 31, 3, 2);
    auto extraction = extractor.Extract(Input(resolver, 1), source);
    ASSERT_TRUE(extraction.IsComplete());
    ASSERT_EQ(source.primitiveTemporalValues.size(), 2u);
    ASSERT_EQ(source.water.size(), 1u);
    ASSERT_EQ(source.particles.size(), 1u);
    EXPECT_EQ(source.primitiveTemporalValues[0].sourceEntity, source.water[0].sourceEntity);
    EXPECT_EQ(source.particles[0].sourceEntity, source.water[0].sourceEntity);

    auto repeatedProxy = source;
    repeatedProxy.renderProxies.primitives[1].id = repeatedProxy.renderProxies.primitives[0].id;
    EXPECT_FALSE(gateway.ObserveExtractionCandidate(repeatedProxy, extraction));

    auto repeatedTemporal = source;
    repeatedTemporal.primitiveTemporalValues[1].primitiveId =
        repeatedTemporal.primitiveTemporalValues[0].primitiveId;
    repeatedTemporal.primitiveTemporalValues[1].ownerId =
        repeatedTemporal.primitiveTemporalValues[0].ownerId;
    ASSERT_NE(repeatedTemporal.primitiveTemporalValues[0].sourceEntity,
              repeatedTemporal.primitiveTemporalValues[1].sourceEntity);
    EXPECT_FALSE(gateway.ObserveExtractionCandidate(repeatedTemporal, extraction));

    auto repeatedEntity = source;
    repeatedEntity.primitiveTemporalValues[1].sourceEntity =
        repeatedEntity.primitiveTemporalValues[0].sourceEntity;
    EXPECT_FALSE(gateway.ObserveExtractionCandidate(repeatedEntity, extraction));

    // Both primitive IDs remain unique and still match the proxy ID set.
    // The source entity/mesh derivation must independently reject this swap.
    auto swappedOwners = source;
    auto& left = swappedOwners.primitiveTemporalValues[0];
    auto& right = swappedOwners.primitiveTemporalValues[1];
    std::swap(left.sourceEntity, right.sourceEntity);
    std::swap(left.source, right.source);
    EXPECT_FALSE(gateway.ObserveExtractionCandidate(swappedOwners, extraction));
    auto wrongGeneration = source;
    ++wrongGeneration.primitiveTemporalValues[0].source.entityGeneration;
    EXPECT_FALSE(gateway.ObserveExtractionCandidate(wrongGeneration, extraction));

    auto repeatedWater = source;
    repeatedWater.water.push_back(source.water.front());
    EXPECT_FALSE(gateway.ObserveExtractionCandidate(repeatedWater, extraction));

    // All invalid inputs leave the exact pending extraction available for a
    // valid source. Mesh, Particle and Water may share the same entity.
    ASSERT_TRUE(gateway.ObserveExtractionCandidate(source, extraction));
    const auto resolution = extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    ASSERT_TRUE(gateway.ResolveObservedCandidate(
        EcsFramePublicationDisposition::Accepted, resolution,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1}));
    const auto entity = source.water.front().sourceEntity;
    EXPECT_TRUE(gateway.BuildMinimumResidentPresentationReceipt(
        runtime, entity, Versions(entity, 77)).has_value());
}

TEST(EcsSceneRenderProofGatewayValidation,
     AcceptedGenerationReplacementKeepsExactRemovalProof)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{408};
    const ECS::EntityHandle original = ECS::EntityHandle::Create(11, 3);
    const ECS::EntityHandle replacement = ECS::EntityHandle::Create(11, 4);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver,
        MakeOutput(runtime, 1, 7), 1, EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1}));
    const auto next = MakeOutput(runtime, 2, 8, true, 11, 0, 51, 4,
                                 false, 0, 31, 3, 1, 4);
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver,
        next, 2, EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 1}));
    const auto retirement = gateway.BeginRetirement(RetirementRequest(runtime, original));
    ASSERT_TRUE(retirement.IsAccepted());
    EXPECT_EQ(gateway.QueryRetirementProof(retirement.token).state,
              EcsSceneAssetRetirementProofState::AppliedNotPresented);
    EXPECT_TRUE(gateway.ObservePublicationProgress(
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 2}));
    EXPECT_EQ(gateway.QueryRetirementProof(retirement.token).state,
              EcsSceneAssetRetirementProofState::Presented);
    EXPECT_TRUE(gateway.AcknowledgeRetirementProof(retirement.token));
    EXPECT_TRUE(gateway.BuildMinimumResidentPresentationReceipt(
        runtime, replacement, Versions(replacement, 8)).has_value());
    EXPECT_FALSE(gateway.BuildMinimumResidentPresentationReceipt(
        runtime, original, Versions(original, 8)).has_value());
}

TEST(EcsSceneRenderProofGatewayValidation,
     OrderedIdentitiesStillRejectDuplicatesAndCarryOnlyAcceptedVisibility)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{410};
    const auto mesh = ECS::EntityHandle::Create(11, 3);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    const auto source = MakeOutput(runtime, 1, 77, true, 11, 0, 51, 4,
                                   false, 0, 31, 3, 2);
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver, source, 1,
        EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1}));

    auto next = source;
    next.snapshotRevision = next.renderProxies.metadata.sequence = 2;
    next.primitiveTemporalValues.front().visibilityWriteVersion = 88;
    const auto second = extractor.Extract(Input(resolver, 2), next);
    ASSERT_TRUE(second.IsFrameOnly());
    auto malformed = next;
    malformed.renderProxies.primitives.back().id = malformed.renderProxies.primitives.front().id;
    malformed.primitiveTemporalValues.back() = malformed.primitiveTemporalValues.front();
    EXPECT_FALSE(gateway.ObserveExtractionCandidate(malformed, second));
    malformed = next;
    malformed.primitiveTemporalValues.pop_back();
    EXPECT_FALSE(gateway.ObserveExtractionCandidate(malformed, second));
    ASSERT_TRUE(gateway.ObserveExtractionCandidate(next, second));
    const auto accepted = extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    ASSERT_TRUE(gateway.ResolveObservedCandidate(EcsFramePublicationDisposition::Accepted, accepted,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 2}));
    const auto receipt = gateway.BuildMinimumResidentPresentationReceipt(runtime, mesh, Versions(mesh, 88));
    ASSERT_TRUE(receipt.has_value());
    EXPECT_EQ(receipt->carryingPresentedFrameSequence, 2u);
    EXPECT_EQ(receipt->frozenSourceSnapshotRevision, 2u);

    next.snapshotRevision = next.renderProxies.metadata.sequence = 3;
    next.primitiveTemporalValues.front().visibilityWriteVersion = 99;
    std::reverse(next.primitiveTemporalValues.begin(), next.primitiveTemporalValues.end());
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver, next, 3,
        EcsFramePublicationDisposition::NotAccepted,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 2}));
    EXPECT_FALSE(gateway.BuildMinimumResidentPresentationReceipt(runtime, mesh, Versions(mesh, 99)));
    EXPECT_TRUE(gateway.BuildMinimumResidentPresentationReceipt(runtime, mesh, Versions(mesh, 88)));
}

TEST(EcsSceneRenderProofGatewayValidation,
     ObservationAcceptsLargeScenesBeyondBoundedRetirementHistory)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{409};
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    constexpr uint32 meshCount = 4101;
    const auto source = MakeOutput(runtime, 1, 77, true, 11, 0, 51, 4,
                                   false, 0, 31, 3, meshCount);
    ASSERT_EQ(source.primitiveTemporalValues.size(), meshCount);
    auto first = extractor.Extract(Input(resolver, 1), source);
    ASSERT_TRUE(first.IsComplete());
    ASSERT_TRUE(gateway.ObserveExtractionCandidate(source, first));
    const auto accepted = extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    ASSERT_TRUE(gateway.ResolveObservedCandidate(
        EcsFramePublicationDisposition::Accepted, accepted,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1}));

    auto next = source;
    next.snapshotRevision = 2;
    next.renderProxies.metadata.sequence = 2;
    next.structuralJournalSequence = 2;
    auto second = extractor.Extract(Input(resolver, 2), next);
    ASSERT_TRUE(second.IsComplete());
    ASSERT_TRUE(second.IsFrameOnly());
    ASSERT_TRUE(gateway.ObserveExtractionCandidate(next, second));
    const auto acceptedFrame = extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    ASSERT_TRUE(gateway.ResolveObservedCandidate(
        EcsFramePublicationDisposition::Accepted, acceptedFrame,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 2}));
    const auto last = ECS::EntityHandle::Create(11 + meshCount - 1, 3);
    const auto receipt = gateway.BuildMinimumResidentPresentationReceipt(runtime, last, Versions(last, 77));
    ASSERT_TRUE(receipt.has_value());
    EXPECT_EQ(receipt->carryingPresentedFrameSequence, 2u);
}

TEST(EcsSceneRenderProofGatewayValidation,
     RetirementWaitsForCompletedPresentationAndAcknowledgementInvalidatesToken)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{411};
    const ECS::EntityHandle meshEntity = ECS::EntityHandle::Create(11, 3);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    static_cast<void>(ExtractAndResolve(extractor,
                                        gateway,
                                        resolver,
                                        MakeOutput(runtime, 1, 7),
                                        1,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 1,
                                         .presentedFrameSequence = 1}));

    const EcsSceneAssetRetirementBeginReceipt begin =
        gateway.BeginRetirement(RetirementRequest(runtime, meshEntity));
    ASSERT_TRUE(begin.IsAccepted());
    const EcsRenderSceneRetirementResolution resolution = ExtractAndResolve(
        extractor,
        gateway,
        resolver,
        MakeOutput(runtime, 2, 0, false),
        2,
        EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 1});
    ASSERT_EQ(resolution.bindingCount, 1U);

    EcsSceneAssetRetirementProof proof = gateway.QueryRetirementProof(begin.token);
    EXPECT_EQ(proof.state, EcsSceneAssetRetirementProofState::AppliedNotPresented);
    EXPECT_EQ(proof.appliedRenderSceneRevision, 2U);
    EXPECT_EQ(proof.presentedFrameSequence, 2U);
    ASSERT_TRUE(gateway.ObservePublicationProgress(
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 2}));
    proof = gateway.QueryRetirementProof(begin.token);
    EXPECT_EQ(proof.state, EcsSceneAssetRetirementProofState::Presented);
    EXPECT_EQ(proof.request.sceneRuntimeId, runtime);
    EXPECT_EQ(proof.request.rootEntity, meshEntity);
    ASSERT_EQ(proof.request.members.size(), 1U);
    EXPECT_EQ(proof.request.members.front(), meshEntity);
    EXPECT_TRUE(gateway.AcknowledgeRetirementProof(begin.token));
    EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::Failed);
}

TEST(EcsSceneRenderProofGatewayValidation,
     NeverPublishedAndSceneOnlyRemovalAreExplicitlySafeWithoutFabricatedFrames)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{421};
    const ECS::EntityHandle meshEntity = ECS::EntityHandle::Create(11, 3);
    const ECS::EntityHandle absent = ECS::EntityHandle::Create(99, 5);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    static_cast<void>(ExtractAndResolve(extractor,
                                        gateway,
                                        resolver,
                                        MakeOutput(runtime, 1, 7),
                                        1,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 1,
                                         .presentedFrameSequence = 1}));

    const EcsSceneAssetRetirementBeginReceipt never =
        gateway.BeginRetirement(RetirementRequest(runtime, absent));
    ASSERT_TRUE(never.IsAccepted());
    const EcsSceneAssetRetirementProof neverProof =
        gateway.QueryRetirementProof(never.token);
    EXPECT_EQ(neverProof.state, EcsSceneAssetRetirementProofState::NeverPublished);
    EXPECT_EQ(neverProof.appliedRenderSceneRevision, 0U);
    EXPECT_EQ(neverProof.presentedFrameSequence, 0U);
    EXPECT_TRUE(gateway.AcknowledgeRetirementProof(never.token));

    const EcsSceneAssetRetirementBeginReceipt begin =
        gateway.BeginRetirement(RetirementRequest(runtime, meshEntity));
    ASSERT_TRUE(begin.IsAccepted());
    const EcsRenderSceneRetirementResolution sceneOnly = ExtractAndResolve(
        extractor,
        gateway,
        resolver,
        MakeOutput(runtime, 2, 0, false),
        2,
        EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 1});
    EXPECT_EQ(sceneOnly.bindingCount, 0U);
    EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::Pending);

    static_cast<void>(ExtractAndResolve(extractor,
                                        gateway,
                                        resolver,
                                        MakeOutput(ECS::SceneRuntimeId{462}, 1, 0, false),
                                        3,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 3,
                                         .presentedFrameSequence = 3}));
    EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::Presented);
}

TEST(EcsSceneRenderProofGatewayValidation,
     AcceptedHistorySurvivesSceneOnlyRemovalRejectedReappearanceAndDelayedPresentation)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{427};
    const auto original = ECS::EntityHandle::Create(11, 3);
    const auto replacement = ECS::EntityHandle::Create(11, 4);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver,
        MakeOutput(runtime, 1, 7), 1, EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1}));
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver,
        MakeOutput(runtime, 2, 0, false), 2,
        EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 1}));

    // Register after the scene-only removal. The current member set is
    // empty, but the prior presentation still requires a carrying frame.
    const auto retirement = gateway.BeginRetirement(RetirementRequest(runtime, original));
    ASSERT_TRUE(retirement.IsAccepted());
    EXPECT_EQ(EcsSceneAssetRetirementProofState::Pending,
              gateway.QueryRetirementProof(retirement.token).state);
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver,
        MakeOutput(runtime, 3, 8), 3, EcsFramePublicationDisposition::NotAccepted,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 1}));
    EXPECT_EQ(EcsSceneAssetRetirementProofState::Pending,
              gateway.QueryRetirementProof(retirement.token).state);
    const auto next = MakeOutput(runtime, 4, 9, true, 11, 0, 51, 4,
                                 false, 0, 31, 3, 1, 4);
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver,
        next, 4, EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 3, .presentedFrameSequence = 1}));
    EXPECT_EQ(EcsSceneAssetRetirementProofState::AppliedNotPresented,
              gateway.QueryRetirementProof(retirement.token).state);
    EXPECT_FALSE(gateway.BuildMinimumResidentPresentationReceipt(
        runtime, replacement, Versions(replacement, 9)));
    ASSERT_TRUE(gateway.ObservePublicationProgress(
        {.appliedRenderSceneRevision = 3, .presentedFrameSequence = 4}));
    EXPECT_EQ(EcsSceneAssetRetirementProofState::Presented,
              gateway.QueryRetirementProof(retirement.token).state);
    EXPECT_TRUE(gateway.AcknowledgeRetirementProof(retirement.token));
    const auto earlier = gateway.BuildMinimumResidentPresentationReceipt(
        runtime, original, Versions(original, 7));
    const auto later = gateway.BuildMinimumResidentPresentationReceipt(
        runtime, replacement, Versions(replacement, 9));
    ASSERT_TRUE(earlier);
    ASSERT_TRUE(later);
    EXPECT_EQ(1u, earlier->carryingPresentedFrameSequence);
    EXPECT_EQ(4u, later->carryingPresentedFrameSequence);
    EXPECT_FALSE(gateway.BuildMinimumResidentPresentationReceipt(
        runtime, original, Versions(original, 8)));
}

TEST(EcsSceneRenderProofGatewayValidation,
     SceneOnlyRemovalReappearingInAcceptedFrameCannotReleaseRetirementProof)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{426};
    const ECS::EntityHandle meshEntity = ECS::EntityHandle::Create(11, 3);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    static_cast<void>(ExtractAndResolve(extractor,
                                        gateway,
                                        resolver,
                                        MakeOutput(runtime, 1, 7),
                                        1,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 1,
                                         .presentedFrameSequence = 1}));

    const EcsSceneAssetRetirementBeginReceipt begin =
        gateway.BeginRetirement(RetirementRequest(runtime, meshEntity));
    ASSERT_TRUE(begin.IsAccepted());

    const EcsRenderSceneRetirementResolution sceneOnly = ExtractAndResolve(
        extractor,
        gateway,
        resolver,
        MakeOutput(runtime, 2, 0, false),
        2,
        EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 1});
    EXPECT_TRUE(sceneOnly.Empty());
    EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::Pending);

    const EcsRenderSceneRetirementResolution reintroduced = ExtractAndResolve(
        extractor,
        gateway,
        resolver,
        MakeOutput(runtime, 3, 8),
        3,
        EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 3, .presentedFrameSequence = 3});
    EXPECT_TRUE(reintroduced.Empty());
    EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::Pending);
}

TEST(EcsSceneRenderProofGatewayValidation,
     SkippedAcceptedFramesDoNotAcquirePresentationProofFromLaterFrames)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{429};
    const auto mesh = ECS::EntityHandle::Create(11, 3);
    const auto sky = ECS::EntityHandle::Create(31, 3);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    auto source = MakeOutput(runtime, 1, 77, true, 11, 0, 51, 4, true, 71);
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver, source, 1,
        EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 0}));
    source = MakeOutput(runtime, 2, 88, true, 11, 0, 51, 4, true, 72);
    source.renderProxies.primitives.front().worldMatrix[3].x += 1.0f;
    source.skyboxes.front().exposure += 0.1f;
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver, source, 2,
        EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 2}));
    EXPECT_FALSE(gateway.BuildMinimumResidentPresentationReceipt(runtime, mesh, Versions(mesh, 77)));
    EXPECT_TRUE(gateway.BuildMinimumResidentPresentationReceipt(runtime, mesh, Versions(mesh, 88)));
    EXPECT_TRUE(gateway.BuildEnvironmentPresentationReceipt(runtime, sky, 72));

    // Return to the skipped Skybox version. Neither frame 1 nor frame 3
    // has been observed presented, even though frame 2 was presented.
    source = MakeOutput(runtime, 3, 99, true, 11, 0, 51, 4, true, 71);
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver, source, 3,
        EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 3, .presentedFrameSequence = 2}));
    EXPECT_FALSE(gateway.BuildEnvironmentPresentationReceipt(runtime, sky, 71));
    EXPECT_FALSE(gateway.BuildMinimumResidentPresentationReceipt(runtime, mesh, Versions(mesh, 99)));
    ASSERT_TRUE(gateway.ObservePublicationProgress(
        {.appliedRenderSceneRevision = 3, .presentedFrameSequence = 3}));
    const auto current = gateway.BuildEnvironmentPresentationReceipt(runtime, sky, 71);
    ASSERT_TRUE(current);
    EXPECT_EQ(3u, current->carryingPresentedFrameSequence);
    EXPECT_TRUE(gateway.BuildMinimumResidentPresentationReceipt(runtime, mesh, Versions(mesh, 88)));
    EXPECT_FALSE(gateway.BuildMinimumResidentPresentationReceipt(runtime, mesh, Versions(mesh, 77)));
}

TEST(EcsSceneRenderProofGatewayValidation, EnvironmentAddedAfterLongHistoryStillAcquiresPresentationProof)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{431};
    const auto sky = ECS::EntityHandle::Create(31, 3);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    // More frames than the gateway retains, so its oldest entries are gone.
    constexpr uint64 HistoryFrames = 200;
    for (uint64 sequence = 1; sequence <= HistoryFrames; ++sequence)
    {
        static_cast<void>(ExtractAndResolve(extractor, gateway, resolver, MakeOutput(runtime, sequence, 7), sequence,
                                            EcsFramePublicationDisposition::Accepted,
                                            {.appliedRenderSceneRevision = extractor.GetAcceptedSceneRevision() + 1,
                                             .presentedFrameSequence = sequence - 1}));
    }
    constexpr uint64 SkyFrame = HistoryFrames + 1;
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver,
                                        MakeOutput(runtime, SkyFrame, 7, true, 11, 0, 51, 4, true, 71), SkyFrame,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = HistoryFrames}));
    EXPECT_FALSE(gateway.BuildEnvironmentPresentationReceipt(runtime, sky, 71));
    ASSERT_TRUE(gateway.ObservePublicationProgress(
        {.appliedRenderSceneRevision = extractor.GetAcceptedSceneRevision(), .presentedFrameSequence = SkyFrame}));
    const auto receipt = gateway.BuildEnvironmentPresentationReceipt(runtime, sky, 71);
    ASSERT_TRUE(receipt);
    EXPECT_EQ(SkyFrame, receipt->carryingPresentedFrameSequence);
}

TEST(EcsSceneRenderProofGatewayValidation,
     ReappearingIdentityRequiresFreshPresentationAfterSecondSceneOnlyRemoval)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{430};
    const auto mesh = ECS::EntityHandle::Create(11, 3);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    for (uint64 sequence = 1; sequence <= 3; ++sequence)
    {
        static_cast<void>(ExtractAndResolve(extractor, gateway, resolver,
            MakeOutput(runtime, sequence, 7, sequence != 2), sequence,
            EcsFramePublicationDisposition::Accepted,
            {.appliedRenderSceneRevision = sequence, .presentedFrameSequence = sequence}));
    }
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver,
        MakeOutput(runtime, 4, 0, false), 4,
        EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame,
        {.appliedRenderSceneRevision = 4, .presentedFrameSequence = 3}));
    const auto begin = gateway.BeginRetirement(RetirementRequest(runtime, mesh));
    ASSERT_TRUE(begin.IsAccepted());
    EXPECT_EQ(EcsSceneAssetRetirementProofState::Pending, gateway.QueryRetirementProof(begin.token).state);
    EXPECT_FALSE(gateway.AcknowledgeRetirementProof(begin.token));
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver,
        MakeOutput(runtime, 5, 0, false), 5, EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 5, .presentedFrameSequence = 3}));
    EXPECT_EQ(EcsSceneAssetRetirementProofState::AppliedNotPresented,
              gateway.QueryRetirementProof(begin.token).state);
    ASSERT_TRUE(gateway.ObservePublicationProgress(
        {.appliedRenderSceneRevision = 5, .presentedFrameSequence = 5}));
    const auto proof = gateway.QueryRetirementProof(begin.token);
    EXPECT_EQ(EcsSceneAssetRetirementProofState::Presented, proof.state);
    EXPECT_EQ(5u, proof.presentedFrameSequence);
    EXPECT_TRUE(gateway.AcknowledgeRetirementProof(begin.token));
}

TEST(EcsSceneRenderProofGatewayValidation,
     BoundRemovalNeedsAnObservedCarryingFrameWithoutTheRetiredEntity)
{
    for (bool reappears : {false, true})
    {
        SCOPED_TRACE(reappears);
        Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
        const ECS::SceneRuntimeId runtime{438};
        const auto mesh = ECS::EntityHandle::Create(11, 3);
        EcsFrameExtractor extractor;
        EcsSceneRenderProofGateway gateway(extractor);
        static_cast<void>(ExtractAndResolve(extractor, gateway, resolver,
            MakeOutput(runtime, 1, 7), 1, EcsFramePublicationDisposition::Accepted,
            {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1}));
        const auto begin = gateway.BeginRetirement(RetirementRequest(runtime, mesh));
        ASSERT_TRUE(begin.IsAccepted());
        const auto removal = ExtractAndResolve(extractor, gateway, resolver,
            MakeOutput(runtime, 2, 0, false), 2, EcsFramePublicationDisposition::Accepted,
            {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 1});
        ASSERT_EQ(1u, removal.bindingCount);
        ASSERT_EQ(EcsSceneAssetRetirementProofState::AppliedNotPresented,
                  gateway.QueryRetirementProof(begin.token).state);

        // Frame 2 was replaced. Frame 3 is either a new entity or the exact
        // previously retired generation, and only frame 3 was presented.
        static_cast<void>(ExtractAndResolve(extractor, gateway, resolver,
            MakeOutput(runtime, 3, 8, true, reappears ? 11u : 12u),
            3, EcsFramePublicationDisposition::Accepted,
            {.appliedRenderSceneRevision = 3, .presentedFrameSequence = 3}));
        const auto proof = gateway.QueryRetirementProof(begin.token);
        if (reappears)
        {
            EXPECT_EQ(EcsSceneAssetRetirementProofState::Failed, proof.state);
            EXPECT_FALSE(gateway.AcknowledgeRetirementProof(begin.token));
            ASSERT_TRUE(gateway.HasOutstandingProofs());
            gateway.ConfirmBackendDrained();
            EXPECT_EQ(EcsSceneAssetRetirementProofState::BackendDrained,
                      gateway.QueryRetirementProof(begin.token).state);
        }
        else
        {
            EXPECT_EQ(EcsSceneAssetRetirementProofState::Presented, proof.state);
            EXPECT_EQ(3u, proof.presentedFrameSequence);
            EXPECT_EQ(2u, proof.appliedRenderSceneRevision);
        }
        EXPECT_TRUE(gateway.AcknowledgeRetirementProof(begin.token));
    }
}

TEST(EcsSceneRenderProofGatewayValidation,
     ConfirmedDeviceLossPreservesAnUnrelatedFailedProof)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{439};
    const auto mesh = ECS::EntityHandle::Create(11, 3);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    static_cast<void>(ExtractAndResolve(
        extractor, gateway, resolver, MakeOutput(runtime, 1, 7),
        1, EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1}));
    const auto failed = gateway.BeginRetirement(RetirementRequest(runtime, mesh));
    ASSERT_TRUE(failed.IsAccepted());
    static_cast<void>(ExtractAndResolve(
        extractor, gateway, resolver, MakeOutput(runtime, 2, 0, false),
        2, EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 1}));
    static_cast<void>(ExtractAndResolve(
        extractor, gateway, resolver, MakeOutput(runtime, 3, 8, true, 11u),
        3, EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 3, .presentedFrameSequence = 3}));
    ASSERT_EQ(EcsSceneAssetRetirementProofState::Failed,
              gateway.QueryRetirementProof(failed.token).state);

    gateway.ConfirmBackendDrained(true);
    EXPECT_FALSE(gateway.HasConfirmedDeviceLostTeardown());

    ASSERT_TRUE(gateway.ObservePublicationProgress(
        {.appliedRenderSceneRevision = 3, .presentedFrameSequence = 3, .deviceLost = true}));
    gateway.ConfirmBackendDrained(true);
    EXPECT_TRUE(gateway.HasConfirmedDeviceLostTeardown());
    EXPECT_EQ(EcsSceneAssetRetirementProofState::Failed,
              gateway.QueryRetirementProof(failed.token).state);
    EXPECT_FALSE(gateway.AcknowledgeRetirementProof(failed.token));

    const auto late = gateway.BeginRetirement(RetirementRequest(
        runtime, ECS::EntityHandle::Create(12, 3)));
    ASSERT_TRUE(late.IsAccepted());
    const auto proof = gateway.QueryRetirementProof(late.token);
    EXPECT_EQ(EcsSceneAssetRetirementProofState::BackendDrained, proof.state);
    EXPECT_EQ(proof.appliedRenderSceneRevision, 0u);
    EXPECT_EQ(proof.presentedFrameSequence, 0u);
    EXPECT_TRUE(gateway.AcknowledgeRetirementProof(late.token));
    EXPECT_TRUE(gateway.HasOutstandingProofs());
}

TEST(EcsSceneRenderProofGatewayValidation, ModelWithManyPartsIsConfirmed)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{438};
    constexpr uint32 partCount = 10000;
    constexpr uint32 firstPart = 100;
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    static_cast<void>(ExtractAndResolve(
        extractor, gateway, resolver, MakeOutput(runtime, 1, 77, true, firstPart, 0, 51, 4, false, 0, 31, 3, partCount),
        1, EcsFramePublicationDisposition::Accepted, {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1}));

    std::vector<EcsSceneAssetRenderableVisibilityVersion> versions;
    for (uint32 part = 0; part < partCount; ++part)
    {
        versions.push_back(
            {.entity = ECS::EntityHandle::Create(firstPart + part, 3), .entityVisibilityWriteVersion = 77});
    }
    EXPECT_TRUE(
        gateway.BuildMinimumResidentPresentationReceipt(runtime, versions.front().entity, versions).has_value());
}

TEST(EcsSceneRenderProofGatewayValidation,
     LostBoundedHistoryRejectsAbsentRetirementInsteadOfCallingItNeverPublished)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{436};
    constexpr uint32 historyCapacity = 4096;
    const uint32 firstEntityIndex = 100;
    const uint32 missingHistoryEntityIndex =
        firstEntityIndex + historyCapacity;
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor, historyCapacity);

    for (uint64 sequence = 1;
         sequence <= historyCapacity + 1U;
         ++sequence)
    {
        static_cast<void>(ExtractAndResolve(
            extractor,
            gateway,
            resolver,
            MakeOutput(runtime,
                       sequence,
                       sequence,
                       true,
                       firstEntityIndex + static_cast<uint32>(sequence - 1U)),
            sequence,
            EcsFramePublicationDisposition::Accepted,
            {.appliedRenderSceneRevision = sequence,
             .presentedFrameSequence = sequence}));
    }

    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver,
        MakeOutput(runtime, historyCapacity + 2U, 0, false),
        historyCapacity + 2U,
        EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame,
        {.appliedRenderSceneRevision = historyCapacity + 2U,
         .presentedFrameSequence = historyCapacity + 1U}));
    auto mixed = RetirementRequest(runtime, ECS::EntityHandle::Create(firstEntityIndex, 3));
    mixed.members.push_back(ECS::EntityHandle::Create(missingHistoryEntityIndex, 3));
    EXPECT_EQ(EcsSceneAssetRetirementBeginCode::FailedRetained, gateway.BeginRetirement(mixed).code);
    EXPECT_FALSE(gateway.HasOutstandingProofs());

    // The first entity's Mesh is in the full history, but a later Water
    // attachment on its exact generation cannot be admitted to that history.
    // Its previous Mesh removal must not authorize release of both types.
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver,
        MakeOutput(runtime, historyCapacity + 3U, 0, false, 11, FEATURE_WATER, firstEntityIndex, 3),
        historyCapacity + 3U, EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = historyCapacity + 3U,
         .presentedFrameSequence = historyCapacity + 3U}));
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver,
        MakeOutput(runtime, historyCapacity + 4U, 0, false),
        historyCapacity + 4U, EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = historyCapacity + 4U,
         .presentedFrameSequence = historyCapacity + 3U}));
    const auto incomplete = RetirementRequest(runtime, ECS::EntityHandle::Create(firstEntityIndex, 3));
    EXPECT_EQ(EcsSceneAssetRetirementBeginCode::FailedRetained, gateway.BeginRetirement(incomplete).code);
    const auto complete = gateway.BeginRetirement(
        RetirementRequest(runtime, ECS::EntityHandle::Create(firstEntityIndex + 1U, 3)));
    ASSERT_TRUE(complete.IsAccepted());
    EXPECT_EQ(EcsSceneAssetRetirementProofState::Presented,
              gateway.QueryRetirementProof(complete.token).state);
    EXPECT_TRUE(gateway.AcknowledgeRetirementProof(complete.token));

    static_cast<void>(ExtractAndResolve(
        extractor,
        gateway,
        resolver,
        MakeOutput(ECS::SceneRuntimeId{437}, 1, 0, false),
        historyCapacity + 5U,
        EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = historyCapacity + 5U,
         .presentedFrameSequence = historyCapacity + 5U}));
    EXPECT_EQ(EcsSceneAssetRetirementBeginCode::FailedRetained, gateway.BeginRetirement(incomplete).code);

    const EcsSceneAssetRetirementBeginReceipt begin = gateway.BeginRetirement(
        RetirementRequest(runtime,
                          ECS::EntityHandle::Create(missingHistoryEntityIndex, 3)));
    EXPECT_EQ(begin.code, EcsSceneAssetRetirementBeginCode::FailedRetained);
}

TEST(EcsSceneRenderProofGatewayValidation,
     RuntimeSwapFullResetRetainsActualRemovalEvidenceForLateRetirementAdmission)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId firstRuntime{431};
    const ECS::SceneRuntimeId secondRuntime{432};
    const ECS::EntityHandle meshEntity = ECS::EntityHandle::Create(11, 3);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    static_cast<void>(ExtractAndResolve(extractor,
                                        gateway,
                                        resolver,
                                        MakeOutput(firstRuntime, 1, 9),
                                        1,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 1,
                                         .presentedFrameSequence = 1}));
    static_cast<void>(ExtractAndResolve(extractor,
                                        gateway,
                                        resolver,
                                        MakeOutput(secondRuntime, 1, 13),
                                        2,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 2,
                                         .presentedFrameSequence = 2}));

    const EcsSceneAssetRetirementBeginReceipt late =
        gateway.BeginRetirement(RetirementRequest(firstRuntime, meshEntity));
    ASSERT_TRUE(late.IsAccepted());
    const EcsSceneAssetRetirementProof proof = gateway.QueryRetirementProof(late.token);
    EXPECT_EQ(proof.state, EcsSceneAssetRetirementProofState::Presented);
    EXPECT_EQ(proof.appliedRenderSceneRevision, 2U);
    EXPECT_EQ(proof.presentedFrameSequence, 2U);
}

TEST(EcsSceneRenderProofGatewayValidation,
     ProbeOnlyRetirementRequiresExactOwnershipAndPresentedRemoval)
{
    Resolver resolver;
    const ECS::SceneRuntimeId runtime{442};
    const auto entity = ECS::EntityHandle::Create(51, 4);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    const auto source = MakeOutput(runtime, 1, 0, false, 11, FEATURE_PROBE);
    ASSERT_EQ(source.reflectionProbes.size(), 1u);
    ASSERT_FALSE(source.reflectionProbes.front().hasValidData);
    const auto extraction = extractor.Extract(Input(resolver, 1), source);
    ASSERT_TRUE(extraction.IsComplete());
    auto malformed = source;
    ++malformed.reflectionProbes.front().source.entityGeneration;
    EXPECT_FALSE(gateway.ObserveExtractionCandidate(malformed, extraction));
    malformed = source;
    ++malformed.reflectionProbes.front().id;
    EXPECT_FALSE(gateway.ObserveExtractionCandidate(malformed, extraction));
    malformed = source;
    malformed.reflectionProbes.push_back(source.reflectionProbes.front());
    EXPECT_FALSE(gateway.ObserveExtractionCandidate(malformed, extraction));
    ASSERT_TRUE(gateway.ObserveExtractionCandidate(source, extraction));
    const auto accepted = extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    ASSERT_TRUE(gateway.ResolveObservedCandidate(EcsFramePublicationDisposition::Accepted, accepted,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1}));

    const auto begin = gateway.BeginRetirement(RetirementRequest(runtime, entity));
    ASSERT_TRUE(begin.IsAccepted());
    EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state, EcsSceneAssetRetirementProofState::Pending);
    const auto removed = ExtractAndResolve(extractor, gateway, resolver, MakeOutput(runtime, 2, 0, false),
        2, EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 1});
    ASSERT_EQ(removed.bindingCount, 1u);
    EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::AppliedNotPresented);
    ASSERT_TRUE(gateway.ObservePublicationProgress(
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 2}));
    EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state, EcsSceneAssetRetirementProofState::Presented);
    EXPECT_TRUE(gateway.AcknowledgeRetirementProof(begin.token));
}

TEST(EcsSceneRenderProofGatewayValidation,
     SharedMeshAndProbeStayPendingAfterFrameOnlyReuseAndMeshRemoval)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{443};
    const auto entity = ECS::EntityHandle::Create(11, 3);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    for (uint64 sequence : {1u, 2u})
    {
        const auto source = MakeOutput(runtime, sequence, 77, true, 11, FEATURE_PROBE, 11, 3);
        const auto extraction = extractor.Extract(Input(resolver, sequence), source);
        ASSERT_TRUE(extraction.IsComplete());
        EXPECT_EQ(extraction.IsFrameOnly(), sequence == 2);
        ASSERT_TRUE(gateway.ObserveExtractionCandidate(source, extraction));
        const auto accepted = extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
        ASSERT_TRUE(gateway.ResolveObservedCandidate(EcsFramePublicationDisposition::Accepted, accepted,
            {.appliedRenderSceneRevision = 1, .presentedFrameSequence = sequence}));
    }
    const auto begin = gateway.BeginRetirement(RetirementRequest(runtime, entity));
    ASSERT_TRUE(begin.IsAccepted());
    const auto partial = ExtractAndResolve(extractor, gateway, resolver,
        MakeOutput(runtime, 3, 0, false, 11, FEATURE_PROBE, 11, 3), 3,
        EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 3});
    EXPECT_EQ(partial.bindingCount, 0u);
    EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state, EcsSceneAssetRetirementProofState::Pending);
    const auto removed = ExtractAndResolve(extractor, gateway, resolver, MakeOutput(runtime, 4, 0, false),
        4, EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 3, .presentedFrameSequence = 4});
    ASSERT_EQ(removed.bindingCount, 1u);
    EXPECT_EQ(removed.bindings[0].minimumFrameSequence, 4u);
    EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state, EcsSceneAssetRetirementProofState::Presented);
    EXPECT_TRUE(gateway.AcknowledgeRetirementProof(begin.token));
}

TEST(EcsSceneRenderProofGatewayValidation,
     FeatureRetirementCapturesEveryTypeOnOneEntityAndWaitsForPresentation)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{441};
    const ECS::EntityHandle featureEntity = ECS::EntityHandle::Create(51, 4);
    constexpr uint8 allFeatures = FEATURE_PARTICLE | FEATURE_WATER | FEATURE_TERRAIN;
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);

    static_cast<void>(ExtractAndResolve(extractor,
                                        gateway,
                                        resolver,
                                        MakeOutput(runtime, 1, 0, false, 11,
                                                   allFeatures),
                                        1,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 1,
                                         .presentedFrameSequence = 1}));

    const EcsSceneAssetRetirementBeginReceipt begin =
        gateway.BeginRetirement(RetirementRequest(runtime, featureEntity));
    ASSERT_TRUE(begin.IsAccepted());

    EcsFrameExtractionResult partiallyRemoved = extractor.Extract(
        Input(resolver, 2),
        MakeOutput(runtime, 2, 0, false, 11, FEATURE_WATER));
    ASSERT_TRUE(partiallyRemoved.IsComplete());
    ASSERT_EQ(partiallyRemoved.sceneUpdate->particles.size(), 1U);
    EXPECT_EQ(partiallyRemoved.sceneUpdate->particles.front().operation,
              RenderSceneMutationOperation::Remove);
    ASSERT_EQ(partiallyRemoved.sceneUpdate->terrain.size(), 1U);
    EXPECT_EQ(partiallyRemoved.sceneUpdate->terrain.front().operation,
              RenderSceneMutationOperation::Remove);
    EXPECT_TRUE(partiallyRemoved.sceneUpdate->water.empty());
    ASSERT_TRUE(gateway.ObserveExtractionCandidate(
        MakeOutput(runtime, 2, 0, false, 11, FEATURE_WATER), partiallyRemoved));
    const EcsRenderSceneRetirementResolution partialResolution =
        extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    EXPECT_TRUE(partialResolution.Empty());
    ASSERT_TRUE(gateway.ResolveObservedCandidate(
        EcsFramePublicationDisposition::Accepted,
        partialResolution,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 2}));
    EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::Pending);

    const EcsFrozenSceneBridgeOutput removed = MakeOutput(runtime, 3, 0, false);
    EcsFrameExtractionResult finalRemoval = extractor.Extract(Input(resolver, 3), removed);
    ASSERT_TRUE(finalRemoval.IsComplete());
    ASSERT_EQ(finalRemoval.sceneUpdate->water.size(), 1U);
    EXPECT_EQ(finalRemoval.sceneUpdate->water.front().operation,
              RenderSceneMutationOperation::Remove);
    ASSERT_TRUE(gateway.ObserveExtractionCandidate(removed, finalRemoval));
    const EcsRenderSceneRetirementResolution resolution =
        extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    ASSERT_EQ(resolution.bindingCount, 1U);
    ASSERT_TRUE(gateway.ResolveObservedCandidate(
        EcsFramePublicationDisposition::Accepted,
        resolution,
        {.appliedRenderSceneRevision = 3, .presentedFrameSequence = 2}));
    EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::AppliedNotPresented);
    ASSERT_TRUE(gateway.ObservePublicationProgress(
        {.appliedRenderSceneRevision = 3, .presentedFrameSequence = 3}));
    EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::Presented);
}

TEST(EcsSceneRenderProofGatewayValidation,
     FeatureSceneOnlyRemovalReappearanceAndIdentityMismatchesCannotCrossRelease)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{446};
    const ECS::EntityHandle featureEntity = ECS::EntityHandle::Create(51, 4);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);

    static_cast<void>(ExtractAndResolve(extractor,
                                        gateway,
                                        resolver,
                                        MakeOutput(runtime, 1, 0, false, 11,
                                                   FEATURE_PARTICLE),
                                        1,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 1,
                                         .presentedFrameSequence = 1}));

    EcsRenderSceneRetirementBarrier waterOnlyBarrier;
    waterOnlyBarrier.correlation = {.value = 991};
    waterOnlyBarrier.sceneRuntimeId = runtime;
    waterOnlyBarrier.members = {{.entity = featureEntity,
                                 .type = EcsRenderSceneRetainedMemberType::Water}};
    EXPECT_EQ(extractor.SubmitRetirementBarrier(std::move(waterOnlyBarrier)).code,
              EcsRenderSceneRetirementBarrierSubmitCode::NeverPublishedIdentity);

    const EcsSceneAssetRetirementBeginReceipt staleGeneration = gateway.BeginRetirement(
        RetirementRequest(runtime, ECS::EntityHandle::Create(51, 5)));
    ASSERT_TRUE(staleGeneration.IsAccepted());
    EXPECT_EQ(gateway.QueryRetirementProof(staleGeneration.token).state,
              EcsSceneAssetRetirementProofState::NeverPublished);

    const EcsSceneAssetRetirementBeginReceipt begin =
        gateway.BeginRetirement(RetirementRequest(runtime, featureEntity));
    ASSERT_TRUE(begin.IsAccepted());
    const EcsRenderSceneRetirementResolution sceneOnly = ExtractAndResolve(
        extractor,
        gateway,
        resolver,
        MakeOutput(runtime, 2, 0, false),
        2,
        EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 1});
    EXPECT_TRUE(sceneOnly.Empty());
    EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::Pending);

    const EcsRenderSceneRetirementResolution reintroduced = ExtractAndResolve(
        extractor,
        gateway,
        resolver,
        MakeOutput(runtime, 3, 0, false, 11, FEATURE_PARTICLE),
        3,
        EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 3, .presentedFrameSequence = 3});
    EXPECT_TRUE(reintroduced.Empty());
    EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::Pending);
}

TEST(EcsSceneRenderProofGatewayValidation,
     FeatureFullResetAbsenceProvidesRetirementEvidence)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId firstRuntime{451};
    const ECS::SceneRuntimeId secondRuntime{452};
    const ECS::EntityHandle featureEntity = ECS::EntityHandle::Create(51, 4);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);

    static_cast<void>(ExtractAndResolve(extractor,
                                        gateway,
                                        resolver,
                                        MakeOutput(firstRuntime, 1, 0, false, 11,
                                                   FEATURE_TERRAIN),
                                        1,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 1,
                                         .presentedFrameSequence = 1}));
    const EcsSceneAssetRetirementBeginReceipt begin =
        gateway.BeginRetirement(RetirementRequest(firstRuntime, featureEntity));
    ASSERT_TRUE(begin.IsAccepted());

    const EcsRenderSceneRetirementResolution reset = ExtractAndResolve(
        extractor,
        gateway,
        resolver,
        MakeOutput(secondRuntime, 1, 0, false),
        2,
        EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 2});
    ASSERT_EQ(reset.bindingCount, 1U);
    const EcsSceneAssetRetirementProof proof = gateway.QueryRetirementProof(begin.token);
    EXPECT_EQ(proof.state, EcsSceneAssetRetirementProofState::Presented);
    EXPECT_EQ(proof.appliedRenderSceneRevision, 2U);
    EXPECT_EQ(proof.presentedFrameSequence, 2U);
}

TEST(EcsSceneRenderProofGatewayValidation,
     EqualSkyboxReplacementInBothDirectionsRequiresPresentedRetirementProof)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{467};
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    const auto source = [runtime](uint64 revision, uint32 index)
    {
        return MakeOutput(runtime, revision, 0, false, 11, 0, 51, 4, true, 71, index);
    };
    static_cast<void>(ExtractAndResolve(extractor, gateway, resolver, source(1, 31), 1,
        EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1}));

    for (uint64 sequence : {2u, 3u})
    {
        const auto previous = ECS::EntityHandle::Create(sequence == 2 ? 31u : 32u, 3);
        const uint32 next = sequence == 2 ? 32u : 31u;
        const auto begin = gateway.BeginRetirement(RetirementRequest(runtime, previous));
        ASSERT_TRUE(begin.IsAccepted());
        const auto output = source(sequence, next);
        const auto candidate = extractor.Extract(Input(resolver, sequence), output);
        ASSERT_TRUE(candidate.IsComplete());
        ASSERT_FALSE(candidate.IsFrameOnly());
        ASSERT_NE(candidate.sceneUpdate, nullptr);
        EXPECT_FALSE(candidate.sceneUpdate->fullReset);
        ASSERT_TRUE(candidate.sceneUpdate->sky.has_value());
        EXPECT_EQ(candidate.sceneUpdate->sky->operation, RenderSceneMutationOperation::Upsert);
        ASSERT_TRUE(gateway.ObserveExtractionCandidate(output, candidate));
        const auto result = extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
        ASSERT_EQ(result.bindingCount, 1U);
        EXPECT_EQ(result.bindings[0].targetSceneRevision, sequence);
        EXPECT_EQ(result.bindings[0].minimumFrameSequence, sequence);
        ASSERT_TRUE(gateway.ResolveObservedCandidate(EcsFramePublicationDisposition::Accepted, result,
            {.appliedRenderSceneRevision = sequence, .presentedFrameSequence = sequence - 1}));
        EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state,
                  EcsSceneAssetRetirementProofState::AppliedNotPresented);
        EXPECT_FALSE(gateway.AcknowledgeRetirementProof(begin.token));
        ASSERT_TRUE(gateway.ObservePublicationProgress(
            {.appliedRenderSceneRevision = sequence, .presentedFrameSequence = sequence}));
        EXPECT_EQ(gateway.QueryRetirementProof(begin.token).state,
                  EcsSceneAssetRetirementProofState::Presented);
        EXPECT_TRUE(gateway.AcknowledgeRetirementProof(begin.token));
    }
}

TEST(EcsSceneRenderProofGatewayValidation,
     EnvironmentReceiptRequiresTheLatestExactSkyboxCandidateToBePresented)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{461};
    const ECS::EntityHandle skyboxEntity = ECS::EntityHandle::Create(31, 3);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);

    static_cast<void>(ExtractAndResolve(extractor,
                                        gateway,
                                        resolver,
                                        MakeOutput(runtime, 1, 0, false, 11, 0,
                                                   51, 4, true, 71),
                                        1,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 1,
                                         .presentedFrameSequence = 0}));
    EXPECT_FALSE(gateway.BuildEnvironmentPresentationReceipt(
                     runtime, skyboxEntity, 71)
                     .has_value());

    ASSERT_TRUE(gateway.ObservePublicationProgress(
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1}));
    const auto receipt = gateway.BuildEnvironmentPresentationReceipt(
        runtime, skyboxEntity, 71);
    ASSERT_TRUE(receipt.has_value());
    EXPECT_TRUE(receipt->IsValid());
    EXPECT_EQ(receipt->frozenSourceSnapshotRevision, 1U);
    EXPECT_EQ(receipt->renderSceneRevision, 1U);
    EXPECT_EQ(receipt->carryingPresentedFrameSequence, 1U);
    EXPECT_FALSE(gateway.BuildEnvironmentPresentationReceipt(
                     runtime, skyboxEntity, 72)
                     .has_value());
    EXPECT_FALSE(gateway.BuildEnvironmentPresentationReceipt(
                     runtime, ECS::EntityHandle::Create(31, 4), 71)
                     .has_value());
    EXPECT_FALSE(gateway.BuildEnvironmentPresentationReceipt(
                     ECS::SceneRuntimeId{462}, skyboxEntity, 71)
                     .has_value());

    EcsFrozenSceneBridgeOutput sceneOnlyOutput =
        MakeOutput(runtime, 2, 0, false, 11, 0, 51, 4, true, 72);
    sceneOnlyOutput.skyboxes.front().exposure += 0.1f;
    const EcsRenderSceneRetirementResolution sceneOnly = ExtractAndResolve(
        extractor,
        gateway,
        resolver,
        sceneOnlyOutput,
        2,
        EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 1});
    EXPECT_TRUE(sceneOnly.Empty());
    EXPECT_FALSE(gateway.BuildEnvironmentPresentationReceipt(
                     runtime, skyboxEntity, 71)
                     .has_value());
    EXPECT_FALSE(gateway.BuildEnvironmentPresentationReceipt(
                     runtime, skyboxEntity, 72)
                     .has_value());

    static_cast<void>(ExtractAndResolve(extractor,
                                        gateway,
                                        resolver,
                                        MakeOutput(runtime, 3, 0, false),
                                        3,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 3,
                                         .presentedFrameSequence = 3}));
    EXPECT_FALSE(gateway.BuildEnvironmentPresentationReceipt(
                     runtime, skyboxEntity, 71)
                     .has_value());
}

TEST(EcsSceneRenderProofGatewayValidation,
     EnvironmentReceiptAcceptsTheRegistryInitialSkyboxWriteVersion)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{463};
    const ECS::EntityHandle skyboxEntity = ECS::EntityHandle::Create(31, 3);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);

    static_cast<void>(ExtractAndResolve(extractor,
                                        gateway,
                                        resolver,
                                        MakeOutput(runtime, 1, 0, false, 11, 0,
                                                   51, 4, true, 0),
                                        1,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 1,
                                         .presentedFrameSequence = 1}));

    const auto receipt = gateway.BuildEnvironmentPresentationReceipt(
        runtime, skyboxEntity, 0);
    ASSERT_TRUE(receipt.has_value());
    EXPECT_TRUE(receipt->IsValid());
    EXPECT_EQ(receipt->skyboxWriteVersion, 0U);
}

TEST(EcsSceneRenderProofGatewayValidation,
     EnvironmentReceiptUsesTheNewestCompletedCandidateForTheCurrentExactSkybox)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{464};
    const ECS::EntityHandle skyboxEntity = ECS::EntityHandle::Create(31, 3);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);

    static_cast<void>(ExtractAndResolve(extractor,
                                        gateway,
                                        resolver,
                                        MakeOutput(runtime, 1, 0, false, 11, 0,
                                                   51, 4, true, 73),
                                        1,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 1,
                                         .presentedFrameSequence = 1}));
    static_cast<void>(ExtractAndResolve(extractor,
                                        gateway,
                                        resolver,
                                        MakeOutput(runtime, 2, 0, false, 11, 0,
                                                   51, 4, true, 73),
                                        2,
                                        EcsFramePublicationDisposition::Accepted,
                                        {.appliedRenderSceneRevision = 2,
                                         .presentedFrameSequence = 1}));

    const auto receipt = gateway.BuildEnvironmentPresentationReceipt(
        runtime, skyboxEntity, 73);
    ASSERT_TRUE(receipt.has_value());
    EXPECT_EQ(receipt->frozenSourceSnapshotRevision, 1U);
    EXPECT_EQ(receipt->renderSceneRevision, 1U);
    EXPECT_EQ(receipt->carryingPresentedFrameSequence, 1U);
}

TEST(EcsSceneRenderProofGatewayValidation,
     EnvironmentReceiptSurvivesTrimmedHistoryAndFailsClosedForDuplicatesAndDeviceLoss)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{471};
    const ECS::EntityHandle skyboxEntity = ECS::EntityHandle::Create(31, 3);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);

    EcsFrozenSceneBridgeOutput duplicate =
        MakeOutput(runtime, 1, 0, false, 11, 0, 51, 4, true, 81);
    duplicate.skyboxes.push_back(duplicate.skyboxes.front());
    const EcsFrameExtractionResult invalid = extractor.Extract(Input(resolver, 1), duplicate);
    EXPECT_FALSE(invalid.IsComplete());

    constexpr uint64 presentationHistoryCapacity = 64;
    for (uint64 sequence = 1; sequence <= presentationHistoryCapacity + 1U;
         ++sequence)
    {
        static_cast<void>(ExtractAndResolve(
            extractor,
            gateway,
            resolver,
            MakeOutput(runtime, sequence, 0, false, 11, 0, 51, 4, true, sequence),
            sequence,
            EcsFramePublicationDisposition::Accepted,
            {.appliedRenderSceneRevision = sequence,
             .presentedFrameSequence = sequence}));
    }
    // The presented frame that carries the current version is still retained.
    EXPECT_TRUE(gateway.BuildEnvironmentPresentationReceipt(runtime, skyboxEntity, presentationHistoryCapacity + 1U)
                    .has_value());
    EXPECT_FALSE(gateway.BuildEnvironmentPresentationReceipt(runtime, skyboxEntity, 1U).has_value());
    ASSERT_TRUE(gateway.ObservePublicationProgress(
        {.appliedRenderSceneRevision = presentationHistoryCapacity + 1U,
         .presentedFrameSequence = presentationHistoryCapacity + 1U,
         .deviceLost = true}));
    EXPECT_FALSE(gateway.BuildEnvironmentPresentationReceipt(
                     runtime,
                     skyboxEntity,
                     presentationHistoryCapacity + 1U)
                     .has_value());
}

TEST(EcsSceneRenderProofGatewayValidation,
     OutstandingProofsRemainVisibleUntilTheExactTerminalTokenIsAcknowledged)
{
    Resolver resolver{{{101, {1, 1}}, {201, {2, 1}}}};
    const ECS::SceneRuntimeId runtime{481};
    const ECS::EntityHandle meshEntity = ECS::EntityHandle::Create(11, 3);
    EcsFrameExtractor extractor;
    EcsSceneRenderProofGateway gateway(extractor);
    EXPECT_FALSE(gateway.HasOutstandingProofs());

    static_cast<void>(ExtractAndResolve(
        extractor,
        gateway,
        resolver,
        MakeOutput(runtime, 1, 31),
        1,
        EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1}));
    const EcsSceneAssetRetirementBeginReceipt begin =
        gateway.BeginRetirement(RetirementRequest(runtime, meshEntity));
    ASSERT_TRUE(begin.IsAccepted());
    EXPECT_TRUE(gateway.HasOutstandingProofs());

    static_cast<void>(ExtractAndResolve(
        extractor,
        gateway,
        resolver,
        MakeOutput(runtime, 2, 0, false),
        2,
        EcsFramePublicationDisposition::Accepted,
        {.appliedRenderSceneRevision = 2, .presentedFrameSequence = 2}));
    ASSERT_EQ(gateway.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::Presented);
    EXPECT_TRUE(gateway.HasOutstandingProofs());
    EXPECT_TRUE(gateway.AcknowledgeRetirementProof(begin.token));
    EXPECT_FALSE(gateway.HasOutstandingProofs());
}
