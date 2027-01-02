#include "RenderExtraction/ECS/EcsFrameExtractor.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <limits>
#include <unordered_map>
#include <utility>

namespace
{
using namespace RVX;
using namespace RVX::SceneECS;

struct TestAssetResolver
{
    std::unordered_map<uint64, RenderResourceHandle> handles;
    uint64 rejectedAssetId = 0;
    std::array<uint64, 6> firstResolvedIds{};
    size_t resolutionCount = 0;
};

[[nodiscard]] RenderResourceHandle ResolveAsset(
    void* context,
    AssetId assetId,
    RenderResourceKind) noexcept
{
    auto* resolver = static_cast<TestAssetResolver*>(context);
    if (resolver == nullptr || assetId.value == resolver->rejectedAssetId)
        return {};
    if (resolver->resolutionCount < resolver->firstResolvedIds.size())
        resolver->firstResolvedIds[resolver->resolutionCount] = assetId.value;
    ++resolver->resolutionCount;
    const auto found = resolver->handles.find(assetId.value);
    return found != resolver->handles.end() ? found->second
                                            : RenderResourceHandle{};
}

[[nodiscard]] Mat4 MakeTranslation(float32 x, float32 y = 0.0f, float32 z = 0.0f)
{
    Mat4 value{1.0f};
    value[3] = Vec4(x, y, z, 1.0f);
    return value;
}

[[nodiscard]] FrozenSceneObjectId MakeId(
    ECS::SceneRuntimeId runtimeId,
    ECS::EntityHandle entity,
    FrozenSceneObjectType type,
    uint32 slot = 0)
{
    return MakeFrozenSceneObjectId(runtimeId, entity, type, slot);
}

[[nodiscard]] RenderFeatureSourceIdentity MakeFeatureSource(
    ECS::SceneRuntimeId sceneRuntimeId,
    ECS::EntityHandle entity)
{
    return {
        .sceneRuntimeId = sceneRuntimeId.GetValue(),
        .entitySlot = entity.GetIndex(),
        .entityGeneration = entity.GetGeneration(),
    };
}

[[nodiscard]] FrozenSceneMesh MakeMesh(
    ECS::SceneRuntimeId runtimeId,
    uint32 entityIndex,
    uint64 meshAssetId,
    uint64 firstMaterialAssetId,
    float32 transformX)
{
    const ECS::EntityHandle entity = ECS::EntityHandle::Create(entityIndex, 1);
    FrozenSceneMesh mesh;
    mesh.id = MakeId(runtimeId, entity, FrozenSceneObjectType::Mesh);
    mesh.source.meshAssetId = {.value = meshAssetId};
    mesh.source.submeshCount = 2;
    mesh.visibility.layerMask = 0x01U;
    mesh.visibility.visible = true;
    mesh.visibility.castsShadow = true;
    mesh.visibility.receivesShadow = true;
    mesh.bounds.center = {0.0f, 0.0f, 0.0f};
    mesh.bounds.extents = {1.0f, 1.0f, 1.0f};
    mesh.worldTransform = MakeTranslation(transformX);
    mesh.previousSimulationWorldTransform = MakeTranslation(transformX - 1.0f);
    mesh.transformSourceRevision = 5;
    mesh.previousSimulationSourceRevision = 4;
    mesh.materialSlotsSource.count = 2;
    mesh.materialSlotsSource.values[0] = {
        .materialAssetId = {.value = firstMaterialAssetId},
        .materialMode = RenderMaterialMode::Masked,
    };
    mesh.materialSlotsSource.values[1] = {
        .materialAssetId = {.value = firstMaterialAssetId + 1},
        .materialMode = RenderMaterialMode::Transparent,
    };
    mesh.materialSlots = {
        {
            .id = MakeId(runtimeId, entity, FrozenSceneObjectType::MaterialSlot, 0),
            .source = mesh.materialSlotsSource.values[0],
        },
        {
            .id = MakeId(runtimeId, entity, FrozenSceneObjectType::MaterialSlot, 1),
            .source = mesh.materialSlotsSource.values[1],
        },
    };
    return mesh;
}

[[nodiscard]] FrozenSceneSnapshot MakeSnapshot(
    ECS::SceneRuntimeId runtimeId,
    uint64 revision,
    bool includeSecondMesh = false,
    bool includeSkybox = false)
{
    FrozenSceneSnapshot snapshot;
    snapshot.sceneRuntimeId = runtimeId;
    snapshot.revision = revision;
    snapshot.structuralJournalSequence = revision;
    snapshot.renderWorldTransformWriteVersion = revision;

    const ECS::EntityHandle cameraEntity = ECS::EntityHandle::Create(1, 1);
    FrozenSceneCamera camera;
    camera.id = MakeId(runtimeId, cameraEntity, FrozenSceneObjectType::Camera);
    camera.source.nearPlane = 0.1f;
    camera.source.farPlane = 100.0f;
    camera.source.aspectRatio = 4.0f / 3.0f;
    camera.source.normalizedViewport = {0.0f, 0.0f, 1.0f, 1.0f};
    camera.source.cullingMask = 0x02U;
    camera.worldTransform = MakeTranslation(3.0f, 4.0f, 5.0f);
    snapshot.cameras.push_back(camera);
    snapshot.selectedCamera = camera.id;

    // Reverse source order deliberately: accumulator output must remain ordered by ID.
    if (includeSecondMesh)
    {
        snapshot.meshes.push_back(MakeMesh(runtimeId, 12, 102, 203, 20.0f));
    }
    snapshot.meshes.push_back(MakeMesh(runtimeId, 11, 101, 201, 10.0f));

    FrozenSceneLight light;
    light.id = MakeId(runtimeId, ECS::EntityHandle::Create(21, 1),
                      FrozenSceneObjectType::Light);
    light.source.type = LightType::Point;
    light.source.intensity = 3.0f;
    light.source.intensityUnit = LightIntensityUnit::Candela;
    light.source.colorTemperatureKelvin = 5100.0f;
    light.source.range = 25.0f;
    light.visibility.layerMask = 0x04U;
    light.visibility.visible = true;
    light.worldTransform = MakeTranslation(6.0f, 7.0f, 8.0f);
    snapshot.lights.push_back(light);

    if (includeSkybox)
    {
        FrozenSceneSkybox skybox;
        skybox.id = MakeId(runtimeId, ECS::EntityHandle::Create(31, 1),
                           FrozenSceneObjectType::Skybox);
        skybox.source.mode = SkyboxMode::SolidColor;
        skybox.source.contributesToLighting = false;
        snapshot.skyboxes.push_back(skybox);
    }
    return snapshot;
}

void AddReflectionProbe(FrozenSceneSnapshot& snapshot,
                        uint32 entityIndex = 51,
                        uint64 cubemapAssetId = 701)
{
    const ECS::EntityHandle entity = ECS::EntityHandle::Create(entityIndex, 1);
    FrozenSceneReflectionProbe probe;
    probe.id = MakeId(snapshot.sceneRuntimeId,
                      entity,
                      FrozenSceneObjectType::Probe);
    probe.sourceEntity = entity;
    probe.source.shape = SceneECS::ReflectionProbeShape::Box;
    probe.source.assetSource = SceneECS::ReflectionProbeAssetSource::Baked;
    probe.source.bakedCubemapAssetId = {.value = cubemapAssetId};
    probe.source.influenceExtent = {2.0f, 3.0f, 4.0f};
    probe.source.blendDistance = 0.5f;
    probe.source.boxProjectionSize = {4.0f, 5.0f, 6.0f};
    probe.source.boxProjectionOffset = {0.5f, 1.0f, 1.5f};
    probe.source.priority = 6;
    probe.source.nearClip = 0.25f;
    probe.source.farClip = 125.0f;
    probe.source.useBoxProjection = true;
    probe.source.useHDR = true;
    probe.source.hasValidData = true;
    probe.visibility.layerMask = 0x40u;
    probe.visibility.visible = true;
    probe.worldTransform = MakeTranslation(11.0f, 12.0f, 13.0f);
    probe.transformSourceRevision = 9;
    probe.visibilityWriteVersion = 10;
    snapshot.reflectionProbes.push_back(std::move(probe));
}

void AddTypedFeatureSources(FrozenSceneSnapshot& snapshot)
{
    const ECS::EntityHandle particleEntity = ECS::EntityHandle::Create(41, 0);
    FrozenSceneParticle particle;
    particle.id = MakeId(snapshot.sceneRuntimeId,
                         particleEntity,
                         FrozenSceneObjectType::Particle);
    particle.sourceEntity = particleEntity;
    particle.payloadRevision = 11;
    particle.state.header.captureSequence = 1;
    particle.state.header.configurationRevision = particle.payloadRevision;
    particle.state.header.source =
        MakeFeatureSource(snapshot.sceneRuntimeId, particleEntity);
    snapshot.particles.push_back(std::move(particle));

    const ECS::EntityHandle waterEntity = ECS::EntityHandle::Create(42, 0);
    FrozenSceneWater water;
    water.id = MakeId(snapshot.sceneRuntimeId,
                      waterEntity,
                      FrozenSceneObjectType::Water);
    water.sourceEntity = waterEntity;
    water.payloadRevision = 12;
    water.state.payloadStatus = WaterRenderSnapshotPayloadStatus::Ready;
    water.state.componentId = 4201;
    water.state.surfaceAssetId = {.value = 421};
    water.state.materialAssetId = {.value = 422};
    water.state.worldBounds = AABB({-5.8f, -4.5f, -10.8f}, {5.8f, 0.5f, 10.8f});
    water.state.size = {10.0f, 20.0f};
    water.state.depth = 4.0f;
    water.state.gerstnerWaves.waveCount = 1;
    water.state.gerstnerWaves.waves[0] = {
        .direction = {1.0f, 0.0f}, .amplitude = 0.5f,
        .wavelength = 8.0f, .steepness = 0.5f,
        .speed = 1.0f, .phaseOffsetRadians = 0.0f,
    };
    static_cast<void>(CanonicalizeWaterGerstnerWaveSet(water.state.gerstnerWaves));
    water.state.shallowColor = {0.02f, 0.24f, 0.30f};
    water.state.deepColor = {0.005f, 0.04f, 0.10f};
    water.state.foamColor = {0.92f, 0.96f, 1.0f};
    water.state.absorptionCoefficient = {0.15f, 0.06f, 0.02f};
    water.state.transparency = 0.72f;
    water.state.reflectionStrength = 0.65f;
    water.state.refractionStrength = 0.08f;
    water.state.roughness = 0.08f;
    water.state.normalScale = 1.0f;
    water.state.foamIntensity = 1.0f;
    water.state.foamCrestThreshold = 0.62f;
    water.state.reflectionEnabled = true;
    water.state.refractionEnabled = true;
    water.state.foamEnabled = true;
    water.state.contentHash = water.state.ComputeContentHash();
    water.state.header.captureSequence = 1;
    water.state.header.configurationRevision = water.payloadRevision;
    water.state.header.source =
        MakeFeatureSource(snapshot.sceneRuntimeId, waterEntity);
    snapshot.water.push_back(std::move(water));

    const ECS::EntityHandle terrainEntity = ECS::EntityHandle::Create(43, 0);
    FrozenSceneTerrain terrain;
    terrain.id = MakeId(snapshot.sceneRuntimeId,
                        terrainEntity,
                        FrozenSceneObjectType::Terrain);
    terrain.sourceEntity = terrainEntity;
    terrain.payloadRevision = 13;
    terrain.state.header.captureSequence = 1;
    terrain.state.header.configurationRevision = terrain.payloadRevision;
    terrain.state.header.source =
        MakeFeatureSource(snapshot.sceneRuntimeId, terrainEntity);
    snapshot.terrain.push_back(std::move(terrain));
}

[[nodiscard]] EcsFrozenSceneBridgeOutput MakeBridgeOutput(
    ECS::SceneRuntimeId runtimeId,
    uint64 revision,
    bool includeSecondMesh = false,
    bool includeSkybox = false)
{
    EcsFrozenSceneBridgeOutput output;
    const FrozenSceneSnapshot snapshot =
        MakeSnapshot(runtimeId, revision, includeSecondMesh, includeSkybox);
    EXPECT_TRUE(EcsFrozenSceneBridge{}.Build(snapshot, output));
    return output;
}

[[nodiscard]] EcsFrozenSceneBridgeOutput MakeSkyboxOutput(
    ECS::SceneRuntimeId runtime, uint64 revision, ECS::EntityHandle entity)
{
    auto snapshot = MakeSnapshot(runtime, revision, false, true);
    auto& sky = snapshot.skyboxes.front();
    sky.sourceEntity = entity;
    sky.id = MakeId(runtime, entity, FrozenSceneObjectType::Skybox);
    EcsFrozenSceneBridgeOutput output;
    EXPECT_TRUE(EcsFrozenSceneBridge{}.Build(snapshot, output));
    return output;
}

[[nodiscard]] TestAssetResolver MakeResolver()
{
    TestAssetResolver resolver;
    resolver.handles = {
        {101, {1, 1}}, {102, {2, 1}},
        {201, {3, 1}}, {202, {4, 1}},
        {203, {5, 1}}, {204, {6, 1}}, {701, {7, 1}},
    };
    return resolver;
}

[[nodiscard]] EcsFrameExtractionInput MakeInput(
    TestAssetResolver& resolver,
    uint64 sequence)
{
    EcsFrameExtractionInput input;
    input.sequence = sequence;
    input.worldRevision = 1;
    input.temporalEpoch = 1;
    input.viewFamilyId = 41;
    input.surfaceGeneration = 7;
    input.configurationRevision = 3;
    input.formatRevision = 2;
    input.simulationTick = sequence - 1;
    input.deterministicSeed =
        0x6a09e667U ^ static_cast<uint32>(sequence);
    input.outputWidth = 800;
    input.outputHeight = 600;
    input.absoluteTime = 2.0f;
    input.deltaTime = 1.0f / 60.0f;
    input.assetResolver = {.context = &resolver, .resolve = &ResolveAsset};
    return input;
}

void RemoveMesh(EcsFrozenSceneBridgeOutput& output, uint64 meshAssetId)
{
    const auto mesh = std::find_if(
        output.renderProxies.primitives.begin(), output.renderProxies.primitives.end(),
        [meshAssetId](const RenderPrimitiveProxy& primitive)
        {
            return primitive.meshAssetId == AssetId{meshAssetId};
        });
    ASSERT_NE(mesh, output.renderProxies.primitives.end());
    const uint64 primitiveId = mesh->id.value;
    output.renderProxies.primitives.erase(mesh);
    std::erase_if(output.primitiveTemporalValues,
                  [primitiveId](const EcsFrozenScenePrimitiveTemporalValue& value)
                  {
                      return value.primitiveId.value == primitiveId;
                  });
    std::erase_if(output.materialBindings,
                  [primitiveId](const EcsFrozenSceneMaterialBindingValue& value)
                  {
                      return value.primitiveId.value == primitiveId;
                  });
}

void RemoveLight(EcsFrozenSceneBridgeOutput& output)
{
    ASSERT_EQ(output.renderProxies.lights.size(), 1U);
    output.renderProxies.lights.clear();
    output.lightValues.clear();
}

[[nodiscard]] EcsRenderSceneRetirementBarrier MakeBarrier(
    ECS::SceneRuntimeId runtimeId,
    uint64 correlation,
    std::initializer_list<EcsRenderSceneRetirementMember> members)
{
    EcsRenderSceneRetirementBarrier barrier;
    barrier.correlation = {.value = correlation};
    barrier.sceneRuntimeId = runtimeId;
    barrier.members = members;
    return barrier;
}
} // namespace

TEST(EcsFrameExtractionValidation, SkyWithoutLightingTexturesIsRenderedWithoutAnEnvironment)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    auto source = MakeBridgeOutput(ECS::SceneRuntimeId{82}, 1, false, true);
    source.skyboxes.front().contributesToLighting = true;
    const auto plain = extractor.Extract(MakeInput(resolver, 1), source);
    ASSERT_TRUE(plain.IsComplete());
    ASSERT_NE(plain.sceneUpdate, nullptr);
    EXPECT_FALSE(plain.sceneUpdate->environment.has_value());
    ASSERT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted));

    // One texture alone means that the others are missing or still loading.
    source = MakeBridgeOutput(ECS::SceneRuntimeId{82}, 2, false, true);
    source.skyboxes.front().contributesToLighting = true;
    source.skyboxes.front().irradianceAssetId = {301};
    resolver.handles[301] = {11, 1};
    EXPECT_EQ(extractor.Extract(MakeInput(resolver, 2), source).code,
              EcsFrameExtractionResultCode::RequiredAssetUnresolved);
}

TEST(EcsFrameExtractionValidation, LocalIrradianceRequiresResolutionAndTracksGenerationIndependentlyOfQuality)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    const auto makeSource = [](uint64 revision)
    {
        auto source = MakeBridgeOutput(ECS::SceneRuntimeId{81}, revision, false, true);
        auto& sky = source.skyboxes.front();
        sky.contributesToLighting = true;
        sky.irradianceAssetId = {301};
        sky.prefilteredEnvironmentAssetId = {302};
        sky.brdfLutAssetId = {303};
        sky.localIrradianceAssetId = {304};
        return source;
    };
    const auto source = makeSource(1);
    resolver.handles[301] = {11, 1};
    resolver.handles[302] = {12, 1};
    resolver.handles[303] = {13, 1};
    EXPECT_EQ(extractor.Extract(MakeInput(resolver, 1), source).code,
              EcsFrameExtractionResultCode::RequiredAssetUnresolved);
    EXPECT_FALSE(extractor.HasPendingCandidate());

    resolver.handles[304] = {14, 1};
    const auto first = extractor.Extract(MakeInput(resolver, 1), source);
    ASSERT_TRUE(first.IsComplete());
    ASSERT_NE(first.sceneUpdate, nullptr);
    ASSERT_TRUE(first.sceneUpdate->environment.has_value());
    EXPECT_FALSE(first.frameV5->GetSettings().enableLocalIrradiance);
    EXPECT_EQ(first.sceneUpdate->environment->state.localIrradianceTexture,
              resolver.handles.at(304));
    ASSERT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted));

    ++resolver.handles[304].generation;
    const auto changed = extractor.Extract(MakeInput(resolver, 2), makeSource(2));
    ASSERT_TRUE(changed.IsComplete());
    ASSERT_NE(changed.sceneUpdate, nullptr);
    EXPECT_FALSE(changed.sceneUpdate->fullReset);
    ASSERT_TRUE(changed.sceneUpdate->environment.has_value());
    EXPECT_EQ(changed.sceneUpdate->environment->state.localIrradianceTexture,
              resolver.handles.at(304));
    ASSERT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted));

    auto quality = MakeInput(resolver, 3);
    quality.settings.enableLocalIrradiance = true;
    const auto enabled = extractor.Extract(quality, makeSource(3));
    ASSERT_TRUE(enabled.IsComplete());
    EXPECT_TRUE(enabled.IsFrameOnly());
    EXPECT_TRUE(enabled.frameV5->GetSettings().enableLocalIrradiance);
    ASSERT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted));

    auto legacy = makeSource(4);
    legacy.skyboxes.front().localIrradianceAssetId = {};
    const auto removed = extractor.Extract(MakeInput(resolver, 4), legacy);
    ASSERT_TRUE(removed.IsComplete());
    ASSERT_NE(removed.sceneUpdate, nullptr);
    ASSERT_TRUE(removed.sceneUpdate->environment.has_value());
    EXPECT_FALSE(removed.sceneUpdate->environment->state.localIrradianceTexture.IsValid());
    EXPECT_EQ(removed.sceneUpdate->environment->state.irradianceTexture, resolver.handles.at(301));
}

TEST(EcsFrameExtractionValidation,
     ShuffledPrimitiveSidecarsKeepSlotOrderAndRejectedChangesDoNotLeak)
{
    const ECS::SceneRuntimeId runtime{812};
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    auto source = MakeBridgeOutput(runtime, 1, true);
    ASSERT_EQ(source.primitiveTemporalValues.size(), 2U);
    ASSERT_EQ(source.materialBindings.size(), 4U);
    std::swap(source.primitiveTemporalValues[0], source.primitiveTemporalValues[1]);
    std::swap(source.materialBindings[0], source.materialBindings[3]);
    std::swap(source.materialBindings[1], source.materialBindings[2]);
    std::swap(source.materialBindings[1], source.materialBindings[3]);
    const auto full = extractor.Extract(MakeInput(resolver, 1), source);
    ASSERT_TRUE(full.IsComplete());
    ASSERT_NE(full.sceneUpdate, nullptr);
    ASSERT_EQ(full.sceneUpdate->primitives.size(), 2U);
    source.materialBindings.clear();
    source.primitiveTemporalValues.clear();
    source.renderProxies.primitives.clear();
    for (const auto& mutation : full.sceneUpdate->primitives)
    {
        const auto& primitive = mutation.state;
        const bool first = primitive.mesh == resolver.handles.at(101);
        EXPECT_EQ(primitive.mesh, resolver.handles.at(first ? 101 : 102));
        EXPECT_FLOAT_EQ(primitive.previousWorldTransform[3].x, first ? 9.0f : 19.0f);
        ASSERT_EQ(primitive.submeshes.size(), 2U);
        EXPECT_EQ(primitive.submeshes[0].submeshIndex, 0U);
        EXPECT_EQ(primitive.submeshes[1].submeshIndex, 1U);
        EXPECT_EQ(primitive.submeshes[0].material, resolver.handles.at(first ? 201 : 203));
        EXPECT_EQ(primitive.submeshes[1].material, resolver.handles.at(first ? 202 : 204));
        EXPECT_EQ(primitive.submeshes[0].materialMode, RenderMaterialMode::Masked);
        EXPECT_EQ(primitive.submeshes[1].materialMode, RenderMaterialMode::Transparent);
        EXPECT_EQ(primitive.material, primitive.submeshes[0].material);
    }
    ASSERT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted));
    ++resolver.handles.at(202).generation;
    const auto changed = extractor.Extract(MakeInput(resolver, 2), MakeBridgeOutput(runtime, 2, true));
    ASSERT_TRUE(changed.IsComplete());
    ASSERT_NE(changed.sceneUpdate, nullptr);
    ASSERT_EQ(changed.sceneUpdate->primitives.size(), 1U);
    EXPECT_EQ(changed.sceneUpdate->primitives.front().state.submeshes.at(1).material,
              resolver.handles.at(202));
    ASSERT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::NotAccepted));
    EXPECT_EQ(extractor.GetAcceptedSceneRevision(), 1U);
    --resolver.handles.at(202).generation;
    const auto retry = extractor.Extract(MakeInput(resolver, 3), MakeBridgeOutput(runtime, 2, true));
    ASSERT_TRUE(retry.IsComplete());
    EXPECT_TRUE(retry.IsFrameOnly());
}

TEST(EcsFrameExtractionValidation,
     LargeBindingSetsHandleClusteredIdsAndRebuildEditedBridgeRows)
{
    TestAssetResolver resolver = MakeResolver();
    const ECS::SceneRuntimeId runtime{816};
    auto snapshot = MakeSnapshot(runtime, 1);
    for (uint32 index = 100; index < 131; ++index)
        snapshot.meshes.push_back(MakeMesh(runtime, index, 101, 201, 10.0f));
    EcsFrozenSceneBridge bridge;
    EcsFrozenSceneBridgeOutput output;
    EcsFrameExtractor extractor;
    ASSERT_TRUE(bridge.Build(snapshot, output));
    ASSERT_EQ(output.materialBindings.size(), 64U);
    const auto full = extractor.Extract(MakeInput(resolver, 1), output);
    ASSERT_TRUE(full.IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted));
    output.renderProxies.primitives.front().skinningMatrices.push_back(Mat4{1.0f});
    output.primitiveTemporalValues.back().previousWorldTransform = Mat4{0.0f};
    output.materialBindings.front().materialAssetId = AssetId{999};
    ++snapshot.revision;
    ASSERT_TRUE(bridge.Build(snapshot, output));
    ASSERT_EQ(output.materialBindings.size(), 64U);
    ASSERT_TRUE(output.renderProxies.primitives.front().skinningMatrices.empty());
    const auto rejectDuplicate = [&]
    {
        const auto saved = output.materialBindings.back().id;
        output.materialBindings.back().id = output.materialBindings.front().id;
        const auto failed = extractor.Extract(MakeInput(resolver, 2), output);
        EXPECT_EQ(failed.code, EcsFrameExtractionResultCode::InvalidBridgeOutput);
        EXPECT_FALSE(extractor.HasPendingCandidate());
        output.materialBindings.back().id = saved;
    };
    rejectDuplicate();
    // The inverse multiplier makes all IDs start at bucket zero and forces
    // the bounded probe loop to defer to the complete sorted check.
    uint64 ordinal = 0;
    for (auto& binding : output.materialBindings)
        binding.id = ++ordinal * 0xF1DE83E19937733DULL;
    rejectDuplicate();
    resolver.resolutionCount = 0;
    const auto retry = extractor.Extract(MakeInput(resolver, 2), output);
    ASSERT_TRUE(retry.IsFrameOnly());
    EXPECT_EQ(resolver.resolutionCount, 96U);
    EXPECT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted));
}

TEST(EcsFrameExtractionValidation,
     StaticPrimitivesResolveEverySlotOnceEvenWhenTheLastMaterialChanges)
{
    TestAssetResolver resolver = MakeResolver();
    const ECS::SceneRuntimeId runtime{814};
    EcsFrameExtractor extractor;
    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 1), MakeBridgeOutput(runtime, 1, true)).IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted));
    const auto order = resolver.firstResolvedIds;
    ASSERT_EQ(resolver.resolutionCount, order.size());

    resolver.resolutionCount = 0;
    const auto unchanged = extractor.Extract(MakeInput(resolver, 2), MakeBridgeOutput(runtime, 2, true));
    ASSERT_TRUE(unchanged.IsFrameOnly());
    EXPECT_EQ(resolver.resolutionCount, order.size());
    EXPECT_EQ(resolver.firstResolvedIds, order);
    ASSERT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted));

    // Use the actual callback order, independent of unordered_map iteration on this platform.
    const uint64 lastMaterial = order.back();
    ASSERT_TRUE(lastMaterial == 202 || lastMaterial == 204);
    resolver.rejectedAssetId = lastMaterial;
    const auto source = MakeBridgeOutput(runtime, 3, true);
    const auto failed = extractor.Extract(MakeInput(resolver, 3), source);
    EXPECT_EQ(failed.code, EcsFrameExtractionResultCode::RequiredAssetUnresolved);
    EXPECT_FALSE(extractor.HasPendingCandidate());
    resolver.rejectedAssetId = 0;
    resolver.resolutionCount = 0;
    ++resolver.handles.at(lastMaterial).generation;
    const auto changed = extractor.Extract(MakeInput(resolver, 3), source);
    ASSERT_TRUE(changed.IsComplete());
    EXPECT_EQ(resolver.resolutionCount, order.size());
    EXPECT_EQ(resolver.firstResolvedIds, order);
    ASSERT_NE(changed.sceneUpdate, nullptr);
    ASSERT_EQ(changed.sceneUpdate->primitives.size(), 1U);
    EXPECT_EQ(changed.sceneUpdate->primitives.front().state.submeshes.at(1).material,
              resolver.handles.at(lastMaterial));
    ASSERT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted));
    EXPECT_TRUE(extractor.Extract(MakeInput(resolver, 4), MakeBridgeOutput(runtime, 4, true)).IsFrameOnly());
}

TEST(EcsFrameExtractionValidation,
     UnchangedMeshesSurviveRejectedAndAcceptedLightChangesUntilExactReplacement)
{
    TestAssetResolver resolver = MakeResolver();
    const ECS::SceneRuntimeId runtime{815};
    EcsFrameExtractor extractor;
    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 1), MakeBridgeOutput(runtime, 1, true)).IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted));
    const EcsRenderSceneRetirementMember member{
        ECS::EntityHandle::Create(11, 1), EcsRenderSceneRetainedMemberType::Mesh};
    ASSERT_TRUE(extractor.SubmitRetirementBarrier(MakeBarrier(runtime, 815, {member})).IsAccepted());
    auto lightOnly = MakeBridgeOutput(runtime, 2, true);
    RemoveLight(lightOnly);
    for (auto disposition : {EcsFramePublicationDisposition::NotAccepted,
                             EcsFramePublicationDisposition::Accepted})
    {
        const auto sequence = disposition == EcsFramePublicationDisposition::Accepted ? 3U : 2U;
        const auto candidate = extractor.Extract(MakeInput(resolver, sequence), lightOnly);
        ASSERT_TRUE(candidate.IsComplete());
        ASSERT_NE(candidate.sceneUpdate, nullptr);
        EXPECT_TRUE(candidate.sceneUpdate->primitives.empty());
        EXPECT_EQ(candidate.sceneUpdate->lights.size(), 1U);
        const auto resolution = extractor.ResolveLastPublication(disposition);
        ASSERT_TRUE(resolution.resolvedCandidate);
        EXPECT_EQ(resolution.bindingCount, 0U);
    }

    // Same count and same assets, but one different entity must remove the prior mesh.
    auto replacement = MakeSnapshot(runtime, 3, true);
    replacement.lights.clear();
    replacement.meshes.back() = MakeMesh(runtime, 13, 101, 201, 10.0f);
    EcsFrozenSceneBridgeOutput output;
    ASSERT_TRUE(EcsFrozenSceneBridge{}.Build(replacement, output));
    const auto changed = extractor.Extract(MakeInput(resolver, 4), output);
    ASSERT_TRUE(changed.IsComplete());
    ASSERT_NE(changed.sceneUpdate, nullptr);
    EXPECT_FALSE(changed.sceneUpdate->fullReset);
    EXPECT_EQ(changed.sceneUpdate->primitives.size(), 2U);
    const auto resolution = extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    ASSERT_EQ(resolution.bindingCount, 1U);
    EXPECT_EQ(resolution.bindings[0].correlation.value, 815U);
    EXPECT_EQ(resolution.bindings[0].minimumFrameSequence, 4U);
}

TEST(EcsFrameExtractionValidation,
     InvalidPrimitiveSidecarsCannotReuseAcceptedValidationOrPublishPartialCandidates)
{
    const ECS::SceneRuntimeId runtime{813};
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 1), MakeBridgeOutput(runtime, 1, true)).IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted));
    const auto clean = MakeBridgeOutput(runtime, 2, true);
    ASSERT_EQ(clean.materialBindings.size(), 4U);
    ASSERT_EQ(clean.primitiveTemporalValues.size(), 2U);
    const auto reject = [&](auto corrupt)
    {
        auto dirty = clean;
        corrupt(dirty);
        const auto failed = extractor.Extract(MakeInput(resolver, 2), dirty);
        EXPECT_EQ(failed.code, EcsFrameExtractionResultCode::InvalidBridgeOutput);
        EXPECT_EQ(failed.diagnostics.code, RenderExtractionCode::CountMismatch);
        EXPECT_EQ(failed.sceneUpdate, nullptr);
        EXPECT_EQ(failed.frameV5, nullptr);
        EXPECT_FALSE(extractor.HasPendingCandidate());
        EXPECT_EQ(extractor.GetAcceptedSceneRevision(), 1U);
    };
    reject([](auto& d) { d.renderProxies.primitives.back().id = d.renderProxies.primitives.front().id; });
    reject([](auto& d) { d.primitiveTemporalValues.pop_back(); });
    reject([](auto& d) { d.primitiveTemporalValues.back() = d.primitiveTemporalValues.front(); });
    reject([](auto& d) { ++d.primitiveTemporalValues.front().ownerId; });
    reject([](auto& d) { d.primitiveTemporalValues.front().source = {}; });
    reject([](auto& d) { d.materialBindings.pop_back(); });
    reject([](auto& d) { d.materialBindings.clear(); });
    reject([](auto& d) { d.materialBindings.front().id = 0; });
    reject([](auto& d) { d.materialBindings.front().primitiveId = {}; });
    reject([](auto& d) { d.materialBindings.front().slot = std::numeric_limits<uint32>::max(); });
    reject([](auto& d)
    {
        // An empty span cannot consume the first slot of an adjacent primitive.
        const auto target = d.materialBindings.front().primitiveId;
        for (auto& proxy : d.renderProxies.primitives)
        {
            if (proxy.id.value == target.value)
            {
                proxy.materialAssetIds.clear();
                proxy.materialModes.clear();
            }
        }
    });
    reject([](auto& d) { d.materialBindings.front().slot = 2; });
    reject([](auto& d) { d.materialBindings.front().materialAssetId = AssetId{701}; });
    reject([](auto& d) { d.materialBindings.front().materialMode = RenderMaterialMode::Opaque; });
    reject([](auto& d)
    {
        // Two distinct IDs refer to exactly the same slot and asset.
        const auto id = d.materialBindings.back().id;
        d.materialBindings.back() = d.materialBindings.front();
        d.materialBindings.back().id = id;
    });
    reject([](auto& d)
    {
        // Even valid, disjoint slots on separate primitives cannot share an ID.
        d.materialBindings.back().id = d.materialBindings.front().id;
    });
    const auto retry = extractor.Extract(MakeInput(resolver, 2), clean);
    ASSERT_TRUE(retry.IsComplete());
    EXPECT_TRUE(retry.IsFrameOnly());
}

TEST(EcsFrameExtractionValidation,
     SlotErrorsPreservePrimitiveResolutionAndGlobalValidationPrecedence)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    auto source = MakeBridgeOutput(ECS::SceneRuntimeId{814}, 1, true);
    // Reproduce the original proxy-index traversal without assuming a
    // platform-specific unordered_map order or hard-coding a hashed ID.
    std::unordered_map<uint64, const RenderPrimitiveProxy*> originalOrder;
    originalOrder.reserve(source.renderProxies.primitives.size());
    for (const auto& proxy : source.renderProxies.primitives)
        originalOrder.emplace(proxy.id.value, &proxy);
    ASSERT_EQ(originalOrder.size(), 2U);
    const auto firstId = originalOrder.begin()->first;
    resolver.rejectedAssetId = originalOrder.begin()->second->meshAssetId.value;
    std::erase_if(source.materialBindings, [firstId](const auto& binding)
    {
        return binding.primitiveId.value != firstId;
    });
    ASSERT_EQ(source.materialBindings.size(), 2U);

    // Missing slots on the later primitive are checked after resolving the
    // first one, even when both missing slots have the zero sentinel.
    const auto unresolved = extractor.Extract(MakeInput(resolver, 1), source);
    EXPECT_EQ(unresolved.code, EcsFrameExtractionResultCode::RequiredAssetUnresolved);
    EXPECT_EQ(unresolved.diagnostics.code, RenderExtractionCode::InvalidResourceReference);
    EXPECT_FALSE(extractor.HasPendingCandidate());

    source.materialBindings.back().id = source.materialBindings.front().id;
    const auto duplicate = extractor.Extract(MakeInput(resolver, 1), source);
    EXPECT_EQ(duplicate.code, EcsFrameExtractionResultCode::InvalidBridgeOutput);
    EXPECT_EQ(duplicate.diagnostics.code, RenderExtractionCode::CountMismatch);
    EXPECT_FALSE(extractor.HasPendingCandidate());
}

TEST(EcsFrameExtractionValidation,
     FullIncrementalAndNoOpPacketsPreserveEcsSidecarsWithoutViewFiltering)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    EcsFrozenSceneBridgeOutput first =
        MakeBridgeOutput(ECS::SceneRuntimeId{81}, 1, true);

    EcsFrameExtractionResult full = extractor.Extract(MakeInput(resolver, 1), first);
    ASSERT_TRUE(full.IsComplete());
    EXPECT_EQ(full.frameV5->GetView().identity.sceneRuntimeId,
              first.sceneRuntimeId.GetValue());
    ASSERT_TRUE(first.selectedCameraId.has_value());
    const auto selectedCamera = std::find_if(
        first.cameras.begin(),
        first.cameras.end(),
        [&first](const EcsFrozenSceneCameraValue& camera)
        {
            return camera.id == *first.selectedCameraId;
        });
    ASSERT_NE(selectedCamera, first.cameras.end());
    EXPECT_EQ(full.frameV5->GetView().identity.cameraEntityPacked,
              selectedCamera->sourceEntity.GetPackedValue());
    EXPECT_EQ(full.frameV5->GetView().cameraCutRevision,
              selectedCamera->cutRevision);
    EXPECT_EQ(full.frameV5->GetViewFamily().familyId, 41U);
    EXPECT_EQ(full.frameV5->GetViewFamily().identity.surfaceGeneration, 7U);
    EXPECT_EQ(full.frameV5->GetViewFamily().identity.configurationRevision, 3U);
    EXPECT_EQ(full.frameV5->GetViewFamily().effectTime.simulationTick, 0U);
    ASSERT_NE(full.sceneUpdate, nullptr);
    EXPECT_TRUE(full.sceneUpdate->fullReset);
    EXPECT_EQ(full.sceneUpdate->baseSceneRevision, 0U);
    EXPECT_EQ(full.sceneUpdate->targetSceneRevision, 1U);
    ASSERT_TRUE(full.sceneUpdate->IsStructurallyValid());
    ASSERT_EQ(full.sceneUpdate->primitives.size(), 2U);
    EXPECT_LT(full.sceneUpdate->primitives[0].objectId,
              full.sceneUpdate->primitives[1].objectId);

    const uint64 firstMeshId = std::find_if(
        first.renderProxies.primitives.begin(),
        first.renderProxies.primitives.end(),
        [](const RenderPrimitiveProxy& proxy)
        {
            return proxy.meshAssetId == AssetId{101};
        })->id.value;
    const auto primitiveMutation = std::find_if(
        full.sceneUpdate->primitives.begin(), full.sceneUpdate->primitives.end(),
        [firstMeshId](const RenderPrimitiveMutation& mutation)
        {
            return mutation.objectId == firstMeshId;
        });
    ASSERT_NE(primitiveMutation, full.sceneUpdate->primitives.end());
    const RenderPrimitiveSnapshot& primitive = primitiveMutation->state;
    EXPECT_EQ(primitive.layerMask, 0x01U);
    ASSERT_EQ(primitive.submeshes.size(), 2U);
    EXPECT_EQ(primitive.submeshes[0].submeshIndex, 0U);
    EXPECT_EQ(primitive.submeshes[0].material, (RenderResourceHandle{3, 1}));
    EXPECT_EQ(primitive.submeshes[0].materialMode, RenderMaterialMode::Masked);
    EXPECT_EQ(primitive.submeshes[1].submeshIndex, 1U);
    EXPECT_EQ(primitive.submeshes[1].material, (RenderResourceHandle{4, 1}));
    EXPECT_EQ(primitive.submeshes[1].materialMode,
              RenderMaterialMode::Transparent);
    EXPECT_FLOAT_EQ(primitive.previousWorldTransform[3].x,
                    primitive.worldTransform[3].x - 1.0f);
    ASSERT_EQ(full.sceneUpdate->lights.size(), 1U);
    EXPECT_EQ(full.sceneUpdate->lights[0].state.layerMask, 0x04U);
    EXPECT_EQ(full.sceneUpdate->lights[0].state.intensityUnit,
              RenderLightIntensityUnit::Candela);
    ASSERT_TRUE(full.sceneUpdate->lights[0].state.colorTemperatureKelvin.has_value());
    EXPECT_FLOAT_EQ(*full.sceneUpdate->lights[0].state.colorTemperatureKelvin,
                    5100.0f);
    ASSERT_NE(full.frameV5, nullptr);
    EXPECT_EQ(full.frameV5->GetView().cullingMask, 0x02U);
    EXPECT_EQ(full.frameV5->GetView().viewportWidth, 800U);
    // Neither scene layer overlaps the selected camera mask; both are still
    // retained in the scene update for shared Direct/GPU-driven filtering.
    EXPECT_FALSE(IsRenderLayerVisible(primitive.layerMask,
                                      full.frameV5->GetView().cullingMask));
    EXPECT_FALSE(IsRenderLayerVisible(full.sceneUpdate->lights[0].state.layerMask,
                                      full.frameV5->GetView().cullingMask));
    EXPECT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::Accepted));

    EcsFrozenSceneBridgeOutput incremental =
        MakeBridgeOutput(ECS::SceneRuntimeId{81}, 2, true);
    incremental.renderProxies.primitives.front().worldMatrix[3].x += 3.0f;
    EcsFrameExtractionResult changed =
        extractor.Extract(MakeInput(resolver, 2), incremental);
    ASSERT_TRUE(changed.IsComplete());
    EXPECT_FALSE(changed.sceneUpdate->fullReset);
    EXPECT_EQ(changed.sceneUpdate->baseSceneRevision, 1U);
    EXPECT_EQ(changed.sceneUpdate->targetSceneRevision, 2U);
    ASSERT_EQ(changed.sceneUpdate->primitives.size(), 1U);
    EXPECT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::Accepted));

    EcsFrozenSceneBridgeOutput unchanged =
        MakeBridgeOutput(ECS::SceneRuntimeId{81}, 3, true);
    unchanged.renderProxies.primitives.front().worldMatrix[3].x += 3.0f;
    EcsFrameExtractionResult noOp = extractor.Extract(MakeInput(resolver, 3), unchanged);
    ASSERT_TRUE(noOp.IsComplete());
    EXPECT_TRUE(noOp.IsFrameOnly());
    EXPECT_EQ(noOp.sceneUpdate, nullptr);
    EXPECT_EQ(noOp.targetRenderSceneRevision, 2U);
    EXPECT_EQ(noOp.frameV5->GetHeader().requiredSceneRevision, 2U);
    EXPECT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::Accepted));
    EXPECT_EQ(extractor.GetAcceptedSceneRevision(), 2U);
    EXPECT_EQ(extractor.GetAcceptedFrameSequence(), 3U);

    EcsFrozenSceneBridgeOutput laterMutation =
        MakeBridgeOutput(ECS::SceneRuntimeId{81}, 4, true);
    laterMutation.renderProxies.primitives.front().worldMatrix[3].x += 6.0f;
    EcsFrameExtractionResult incrementalAfterFrameOnly =
        extractor.Extract(MakeInput(resolver, 4), laterMutation);
    ASSERT_TRUE(incrementalAfterFrameOnly.IsComplete());
    EXPECT_FALSE(incrementalAfterFrameOnly.IsFrameOnly());
    ASSERT_NE(incrementalAfterFrameOnly.sceneUpdate, nullptr);
    EXPECT_FALSE(incrementalAfterFrameOnly.sceneUpdate->fullReset);
    EXPECT_EQ(incrementalAfterFrameOnly.sceneUpdate->baseSceneRevision, 2U);
    EXPECT_EQ(incrementalAfterFrameOnly.sceneUpdate->targetSceneRevision, 3U);
}

TEST(EcsFrameExtractionValidation,
     ReflectionProbeResolvesTextureAndProducesRemovalAndRetirementProof)
{
    TestAssetResolver resolver = MakeResolver();
    const ECS::SceneRuntimeId runtime{212};
    FrozenSceneSnapshot firstSnapshot = MakeSnapshot(runtime, 1);
    AddReflectionProbe(firstSnapshot);
    EcsFrozenSceneBridgeOutput first;
    ASSERT_TRUE(EcsFrozenSceneBridge{}.Build(firstSnapshot, first));
    ASSERT_EQ(first.reflectionProbes.size(), 1u);
    const uint64 probeId = first.reflectionProbes.front().id;

    EcsFrameExtractor extractor;
    EcsFrameExtractionResult firstResult =
        extractor.Extract(MakeInput(resolver, 1), first);
    ASSERT_TRUE(firstResult.IsComplete());
    ASSERT_NE(firstResult.sceneUpdate, nullptr);
    ASSERT_EQ(firstResult.sceneUpdate->probes.size(), 1u);
    const RenderProbeMutation& upsert = firstResult.sceneUpdate->probes.front();
    EXPECT_EQ(upsert.operation, RenderSceneMutationOperation::Upsert);
    EXPECT_EQ(upsert.probeId, probeId);
    EXPECT_EQ(upsert.state.source,
              first.reflectionProbes.front().source);
    EXPECT_EQ(upsert.state.texture, (RenderResourceHandle{7, 1}));
    EXPECT_EQ(upsert.state.cullingMask, 0x40u);
    EXPECT_EQ(upsert.state.priority, 6);
    EXPECT_TRUE(upsert.state.hasValidData);
    EXPECT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::Accepted).resolvedCandidate);

    const EcsRenderSceneRetirementMember probeMember{
        .entity = ECS::EntityHandle::Create(51, 1),
        .type = EcsRenderSceneRetainedMemberType::Probe};
    ASSERT_TRUE(extractor.SubmitRetirementBarrier(
        MakeBarrier(runtime, 7001, {probeMember})).IsAccepted());

    EcsFrozenSceneBridgeOutput removed;
    ASSERT_TRUE(EcsFrozenSceneBridge{}.Build(
        MakeSnapshot(runtime, 2), removed));
    EcsFrameExtractionResult removedResult =
        extractor.Extract(MakeInput(resolver, 2), removed);
    ASSERT_TRUE(removedResult.IsComplete());
    ASSERT_NE(removedResult.sceneUpdate, nullptr);
    ASSERT_EQ(removedResult.sceneUpdate->probes.size(), 1u);
    EXPECT_EQ(removedResult.sceneUpdate->probes.front().operation,
              RenderSceneMutationOperation::Remove);
    EXPECT_EQ(removedResult.sceneUpdate->probes.front().probeId, probeId);

    const EcsRenderSceneRetirementResolution resolution =
        extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    ASSERT_EQ(resolution.bindingCount, 1u);
    EXPECT_EQ(resolution.bindings[0].correlation.value, 7001u);
    EXPECT_EQ(resolution.bindings[0].targetSceneRevision, 2u);
    EXPECT_EQ(resolution.bindings[0].minimumFrameSequence, 2u);
}

TEST(EcsFrameExtractionValidation,
     RejectsMissingFrameFamilyEffectAndSurfaceIdentity)
{
    TestAssetResolver resolver = MakeResolver();
    const EcsFrozenSceneBridgeOutput source =
        MakeBridgeOutput(ECS::SceneRuntimeId{91}, 1);

    auto expectInvalid = [&resolver, &source](
                             const auto& invalidateInput)
    {
        EcsFrameExtractor extractor;
        EcsFrameExtractionInput input = MakeInput(resolver, 1);
        invalidateInput(input);
        const EcsFrameExtractionResult result = extractor.Extract(input, source);
        EXPECT_EQ(result.code, EcsFrameExtractionResultCode::InvalidInput);
        EXPECT_EQ(result.frameV5, nullptr);
    };

    expectInvalid([](EcsFrameExtractionInput& input) { input.worldRevision = 0; });
    expectInvalid([](EcsFrameExtractionInput& input) { input.temporalEpoch = 0; });
    expectInvalid([](EcsFrameExtractionInput& input) { input.viewFamilyId = 0; });
    expectInvalid(
        [](EcsFrameExtractionInput& input) { input.surfaceGeneration = 0; });
    expectInvalid(
        [](EcsFrameExtractionInput& input) { input.configurationRevision = 0; });
    expectInvalid(
        [](EcsFrameExtractionInput& input) { input.formatRevision = 0; });
    expectInvalid(
        [](EcsFrameExtractionInput& input) { input.deterministicSeed = 0; });
    expectInvalid(
        [](EcsFrameExtractionInput& input) { input.absoluteTime = -1.0; });
}

TEST(EcsFrameExtractionValidation,
     RejectsCameraIdentityChangedAfterFrozenBridgeBuild)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrozenSceneBridgeOutput source =
        MakeBridgeOutput(ECS::SceneRuntimeId{92}, 1);
    ASSERT_EQ(source.cameras.size(), 1U);
    ++source.cameras.front().view.identity.cameraEntityPacked;

    EcsFrameExtractor extractor;
    const EcsFrameExtractionResult result =
        extractor.Extract(MakeInput(resolver, 1), source);
    EXPECT_EQ(result.code, EcsFrameExtractionResultCode::MissingSelectedCamera);
    EXPECT_EQ(result.frameV5, nullptr);
}

TEST(EcsFrameExtractionValidation,
     CompleteCandidatesCarryUniqueExtractorQualifiedIdentityIntoResolution)
{
    TestAssetResolver resolver = MakeResolver();
    const ECS::SceneRuntimeId runtime{86};
    EcsFrameExtractor extractor;
    EcsFrameExtractor foreignExtractor;

    const EcsFrozenSceneBridgeOutput source = MakeBridgeOutput(runtime, 1);
    EcsFrameExtractionResult candidate =
        extractor.Extract(MakeInput(resolver, 1), source);
    ASSERT_TRUE(candidate.IsComplete());
    EXPECT_TRUE(candidate.candidateIdentity.IsValid());
    EXPECT_EQ(candidate.sourceSceneRuntimeId, runtime);
    EXPECT_EQ(candidate.sourceSnapshotRevision, 1U);
    EXPECT_EQ(extractor.GetPendingCandidateIdentity(), candidate.candidateIdentity);
    EXPECT_TRUE(extractor.MatchesPendingCandidate(
        candidate.candidateIdentity,
        candidate.sourceSceneRuntimeId,
        candidate.sourceSnapshotRevision,
        candidate.sceneUpdate->targetSceneRevision,
        candidate.frameV5->GetHeader().sequence));

    EcsFrameExtractionResult foreign =
        foreignExtractor.Extract(MakeInput(resolver, 1), source);
    ASSERT_TRUE(foreign.IsComplete());
    EXPECT_NE(candidate.candidateIdentity, foreign.candidateIdentity);

    const EcsRenderSceneRetirementResolution resolution =
        extractor.ResolveLastPublication(
            EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame);
    EXPECT_TRUE(resolution.resolvedCandidate);
    EXPECT_EQ(resolution.candidateIdentity, candidate.candidateIdentity);
    EXPECT_EQ(resolution.disposition,
              EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame);
    EXPECT_FALSE(extractor.GetPendingCandidateIdentity().IsValid());
}

TEST(EcsFrameExtractionValidation,
     RuntimeIdentitySwapForcesAFullResetWithContiguousRenderRevision)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;

    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 1),
                                  MakeBridgeOutput(ECS::SceneRuntimeId{91}, 40))
                    .IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::Accepted));

    EcsFrameExtractionResult swapped = extractor.Extract(
        MakeInput(resolver, 2), MakeBridgeOutput(ECS::SceneRuntimeId{92}, 1));
    ASSERT_TRUE(swapped.IsComplete());
    EXPECT_TRUE(swapped.sceneUpdate->fullReset);
    EXPECT_EQ(swapped.sceneUpdate->baseSceneRevision, 0U);
    EXPECT_EQ(swapped.sceneUpdate->targetSceneRevision, 2U);
    ASSERT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::Accepted));
    EXPECT_EQ(extractor.GetAcceptedSceneRuntimeId(), ECS::SceneRuntimeId{92});
    EXPECT_EQ(extractor.GetAcceptedSceneRevision(), 2U);
}

TEST(EcsFrameExtractionValidation,
     CameraClearPolicyAndColorMapExactlyIntoTheV5ViewContract)
{
    TestAssetResolver resolver = MakeResolver();
    const ECS::SceneRuntimeId runtime{96};
    const std::array<std::pair<CameraClearPolicy, RenderViewClearPolicy>, 4>
        policies = {{
            {CameraClearPolicy::Skybox, RenderViewClearPolicy::Skybox},
            {CameraClearPolicy::SolidColor, RenderViewClearPolicy::SolidColor},
            {CameraClearPolicy::DepthOnly, RenderViewClearPolicy::DepthOnly},
            {CameraClearPolicy::Nothing, RenderViewClearPolicy::Nothing},
        }};

    uint64 sequence = 1;
    for (const auto& [sourcePolicy, expectedPolicy] : policies)
    {
        EcsFrameExtractor extractor;
        EcsFrozenSceneBridgeOutput output =
            MakeBridgeOutput(runtime, sequence);
        ASSERT_EQ(output.cameras.size(), 1U);
        output.cameras[0].clearPolicy = sourcePolicy;
        output.cameras[0].clearColor = {0.2f, 0.4f, 0.6f, 0.8f};

        EcsFrameExtractionResult result =
            extractor.Extract(MakeInput(resolver, sequence), output);
        ASSERT_TRUE(result.IsComplete());
        ASSERT_NE(result.frameV5, nullptr);
        EXPECT_EQ(result.frameV5->GetView().clearPolicy, expectedPolicy);
        EXPECT_FLOAT_EQ(result.frameV5->GetView().clearColor.x, 0.2f);
        EXPECT_FLOAT_EQ(result.frameV5->GetView().clearColor.w, 0.8f);
        ++sequence;
    }
}

TEST(EcsFrameExtractionValidation,
     RejectedCandidateDoesNotAdvanceAcceptedBaselineAndSourceGapResets)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    const ECS::SceneRuntimeId runtime{101};

    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 1),
                                  MakeBridgeOutput(runtime, 8))
                    .IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::Accepted));

    EcsFrameExtractionResult rejected = extractor.Extract(
        MakeInput(resolver, 2), MakeBridgeOutput(runtime, 9));
    ASSERT_TRUE(rejected.IsComplete());
    EXPECT_TRUE(rejected.IsFrameOnly());
    EXPECT_EQ(rejected.sceneUpdate, nullptr);
    EXPECT_EQ(rejected.targetRenderSceneRevision, 1U);
    ASSERT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::NotAccepted));
    EXPECT_EQ(extractor.GetAcceptedSceneRevision(), 1U);
    EXPECT_FALSE(extractor.HasPendingCandidate());

    EcsFrameExtractionResult gap = extractor.Extract(
        MakeInput(resolver, 3), MakeBridgeOutput(runtime, 10));
    ASSERT_TRUE(gap.IsComplete());
    EXPECT_TRUE(gap.sceneUpdate->fullReset);
    EXPECT_EQ(gap.sceneUpdate->baseSceneRevision, 0U);
    EXPECT_EQ(gap.sceneUpdate->targetSceneRevision, 2U);
}

TEST(EcsFrameExtractionValidation,
     FailedAssetResolutionFailsClosedAndLeavesTheAcceptedBaselineUntouched)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    const ECS::SceneRuntimeId runtime{111};

    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 1),
                                  MakeBridgeOutput(runtime, 1))
                    .IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::Accepted));

    resolver.rejectedAssetId = 101;
    EcsFrameExtractionResult failed = extractor.Extract(
        MakeInput(resolver, 2), MakeBridgeOutput(runtime, 2));
    EXPECT_EQ(failed.code, EcsFrameExtractionResultCode::RequiredAssetUnresolved);
    EXPECT_FALSE(failed.IsComplete());
    EXPECT_FALSE(extractor.HasPendingCandidate());
    EXPECT_EQ(extractor.GetAcceptedSceneRevision(), 1U);

    resolver.rejectedAssetId = 0;
    EcsFrameExtractionResult retry = extractor.Extract(
        MakeInput(resolver, 3), MakeBridgeOutput(runtime, 2));
    ASSERT_TRUE(retry.IsComplete());
    EXPECT_TRUE(retry.IsFrameOnly());
    EXPECT_EQ(retry.sceneUpdate, nullptr);
    EXPECT_EQ(retry.targetRenderSceneRevision, 1U);
}

TEST(EcsFrameExtractionValidation,
     SceneOnlyAcceptanceAdvancesSceneButDefersRetirementUntilNextAcceptedFrame)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    const ECS::SceneRuntimeId runtime{121};
    const EcsRenderSceneRetirementMember meshMember{
        ECS::EntityHandle::Create(11, 1),
        EcsRenderSceneRetainedMemberType::Mesh};

    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 1),
                                  MakeBridgeOutput(runtime, 1))
                    .IsComplete());
    EXPECT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::Accepted));
    EXPECT_EQ(extractor.GetAcceptedFrameSequence(), 1U);

    ASSERT_TRUE(extractor.SubmitRetirementBarrier(
                    MakeBarrier(runtime, 701, {meshMember}))
                    .IsAccepted());
    EcsFrozenSceneBridgeOutput removed = MakeBridgeOutput(runtime, 2);
    RemoveMesh(removed, 101);
    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 2), removed).IsComplete());
    const EcsRenderSceneRetirementResolution sceneOnly =
        extractor.ResolveLastPublication(
            EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame);
    EXPECT_TRUE(sceneOnly);
    EXPECT_TRUE(sceneOnly.Empty());
    EXPECT_EQ(extractor.GetAcceptedSceneRevision(), 2U);
    EXPECT_EQ(extractor.GetAcceptedFrameSequence(), 1U);

    EcsFrozenSceneBridgeOutput recovery = removed;
    recovery.snapshotRevision = 3;
    recovery.renderProxies.metadata.sequence = 3;
    EcsFrameExtractionResult recoveryFull =
        extractor.Extract(MakeInput(resolver, 3), recovery);
    ASSERT_TRUE(recoveryFull.IsComplete());
    EXPECT_TRUE(recoveryFull.sceneUpdate->fullReset);
    EXPECT_TRUE(extractor.HasPendingCandidate());
    const EcsFrameExtractionResult recoveryCandidate = extractor.Extract(
        MakeInput(resolver, 4), recovery);
    EXPECT_EQ(recoveryCandidate.code,
              EcsFrameExtractionResultCode::CandidatePublicationPending);

    const EcsRenderSceneRetirementResolution recovered =
        extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    ASSERT_TRUE(recovered);
    ASSERT_EQ(recovered.bindingCount, 1U);
    EXPECT_EQ(recovered.bindings[0].correlation.value, 701U);
    EXPECT_EQ(recovered.bindings[0].targetSceneRevision, 2U);
    EXPECT_EQ(recovered.bindings[0].minimumFrameSequence, 3U);
    EXPECT_EQ(extractor.GetAcceptedFrameSequence(), 3U);
}

TEST(EcsFrameExtractionValidation,
     SceneOnlyRemovalReappearingBeforePresentationRearmsTheExactBarrier)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    const ECS::SceneRuntimeId runtime{126};
    const EcsRenderSceneRetirementMember meshMember{
        ECS::EntityHandle::Create(11, 1),
        EcsRenderSceneRetainedMemberType::Mesh};

    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 1),
                                  MakeBridgeOutput(runtime, 1))
                    .IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::Accepted));
    ASSERT_TRUE(extractor.SubmitRetirementBarrier(
                    MakeBarrier(runtime, 706, {meshMember}))
                    .IsAccepted());

    EcsFrozenSceneBridgeOutput removed = MakeBridgeOutput(runtime, 2);
    RemoveMesh(removed, 101);
    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 2), removed).IsComplete());
    const EcsRenderSceneRetirementResolution sceneOnly =
        extractor.ResolveLastPublication(
            EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame);
    ASSERT_TRUE(sceneOnly.resolvedCandidate);
    EXPECT_TRUE(sceneOnly.Empty());

    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 3),
                                  MakeBridgeOutput(runtime, 3))
                    .IsComplete());
    const EcsRenderSceneRetirementResolution reintroduced =
        extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    EXPECT_TRUE(reintroduced.resolvedCandidate);
    EXPECT_TRUE(reintroduced.Empty());

    EcsFrozenSceneBridgeOutput removedAgain = MakeBridgeOutput(runtime, 4);
    RemoveMesh(removedAgain, 101);
    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 4), removedAgain).IsComplete());
    const EcsRenderSceneRetirementResolution released =
        extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    ASSERT_EQ(released.bindingCount, 1U);
    EXPECT_EQ(released.bindings[0].correlation.value, 706U);
    EXPECT_EQ(released.bindings[0].targetSceneRevision, 4U);
    EXPECT_EQ(released.bindings[0].minimumFrameSequence, 4U);
}

TEST(EcsFrameExtractionValidation,
     RejectedCandidatesConsumeTheirCompletedSequenceWithoutAdvancingScene)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    const ECS::SceneRuntimeId runtime{131};

    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 1),
                                  MakeBridgeOutput(runtime, 1))
                    .IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::Accepted));
    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 2),
                                  MakeBridgeOutput(runtime, 2))
                    .IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::NotAccepted));
    EXPECT_EQ(extractor.GetAcceptedSceneRevision(), 1U);

    EcsFrameExtractionResult repeated = extractor.Extract(
        MakeInput(resolver, 2), MakeBridgeOutput(runtime, 3));
    EXPECT_EQ(repeated.code,
              EcsFrameExtractionResultCode::NonMonotonicFrameSequence);
    EXPECT_FALSE(repeated.IsComplete());

    EcsFrameExtractionResult next = extractor.Extract(
        MakeInput(resolver, 3), MakeBridgeOutput(runtime, 3));
    ASSERT_TRUE(next.IsComplete());
    EXPECT_TRUE(next.sceneUpdate->fullReset);
}

TEST(EcsFrameExtractionValidation,
     RetirementBarrierCapturesExactEcsMembersAndReleasesAfterContiguousRemoval)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    const ECS::SceneRuntimeId runtime{141};
    const EcsRenderSceneRetirementMember meshMember{
        ECS::EntityHandle::Create(11, 1),
        EcsRenderSceneRetainedMemberType::Mesh};
    const EcsRenderSceneRetirementMember lightMember{
        ECS::EntityHandle::Create(21, 1),
        EcsRenderSceneRetainedMemberType::Light};
    const EcsRenderSceneRetirementMember skyMember{
        ECS::EntityHandle::Create(31, 1),
        EcsRenderSceneRetainedMemberType::Skybox};

    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 1),
                                  MakeBridgeOutput(runtime, 1, false, true))
                    .IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::Accepted));
    const EcsRenderSceneRetirementBarrierSubmitResult submitted =
        extractor.SubmitRetirementBarrier(
            MakeBarrier(runtime, 711, {meshMember, lightMember, skyMember}));
    ASSERT_TRUE(submitted.IsAccepted());
    EXPECT_EQ(submitted.publishedMemberCount, 3U);
    EXPECT_EQ(submitted.ignoredNeverPublishedMemberCount, 0U);

    EcsFrozenSceneBridgeOutput removed =
        MakeBridgeOutput(runtime, 2, false, false);
    RemoveMesh(removed, 101);
    RemoveLight(removed);
    EcsFrameExtractionResult candidate = extractor.Extract(MakeInput(resolver, 2), removed);
    ASSERT_TRUE(candidate.IsComplete());
    EXPECT_FALSE(candidate.sceneUpdate->fullReset);
    ASSERT_EQ(candidate.sceneUpdate->primitives.size(), 1U);
    EXPECT_EQ(candidate.sceneUpdate->primitives[0].operation,
              RenderSceneMutationOperation::Remove);
    ASSERT_EQ(candidate.sceneUpdate->lights.size(), 1U);
    EXPECT_EQ(candidate.sceneUpdate->lights[0].operation,
              RenderSceneMutationOperation::Remove);
    ASSERT_TRUE(candidate.sceneUpdate->sky.has_value());
    EXPECT_EQ(candidate.sceneUpdate->sky->operation,
              RenderSceneMutationOperation::Remove);

    const EcsRenderSceneRetirementResolution resolution =
        extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    ASSERT_EQ(resolution.bindingCount, 1U);
    EXPECT_EQ(resolution.bindings[0].correlation.value, 711U);
    EXPECT_EQ(resolution.bindings[0].targetSceneRevision, 2U);
    EXPECT_EQ(resolution.bindings[0].minimumFrameSequence, 2U);
}

TEST(EcsFrameExtractionValidation,
     SkyboxReplacementRequiresAcceptedIdentityChangeToReleaseBarrier)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    const ECS::SceneRuntimeId runtime{147};
    const auto first = ECS::EntityHandle::Create(31, 1);
    const auto second = ECS::EntityHandle::Create(31, 2);
    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 1),
                                  MakeSkyboxOutput(runtime, 1, first)).IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted));
    ASSERT_TRUE(extractor.SubmitRetirementBarrier(MakeBarrier(
        runtime, 712, {{first, EcsRenderSceneRetainedMemberType::Skybox}})).IsAccepted());

    auto changed = MakeSkyboxOutput(runtime, 2, second);
    changed.skyboxes.front().exposure += 0.5f;
    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 2), changed).IsComplete());
    EXPECT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::NotAccepted).Empty());
    EXPECT_EQ(extractor.GetAcceptedSceneRevision(), 1U);

    auto edit = MakeSkyboxOutput(runtime, 2, first);
    edit.skyboxes.front().exposure += 0.25f;
    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 3), edit).IsComplete());
    EXPECT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted).Empty());
    auto unchanged = MakeSkyboxOutput(runtime, 3, first);
    unchanged.skyboxes.front().exposure = edit.skyboxes.front().exposure;
    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 4), unchanged).IsFrameOnly());
    EXPECT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted).Empty());

    auto replacement = MakeSkyboxOutput(runtime, 4, second);
    replacement.skyboxes.front().exposure = changed.skyboxes.front().exposure;
    const auto candidate = extractor.Extract(MakeInput(resolver, 5), replacement);
    ASSERT_TRUE(candidate.IsComplete());
    ASSERT_NE(candidate.sceneUpdate, nullptr);
    EXPECT_FALSE(candidate.sceneUpdate->fullReset);
    ASSERT_TRUE(candidate.sceneUpdate->sky.has_value());
    EXPECT_EQ(candidate.sceneUpdate->sky->operation, RenderSceneMutationOperation::Upsert);
    const auto result = extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    ASSERT_EQ(result.bindingCount, 1U);
    EXPECT_EQ(result.bindings[0].correlation.value, 712U);
    EXPECT_EQ(result.bindings[0].targetSceneRevision, 3U);
    EXPECT_EQ(result.bindings[0].minimumFrameSequence, 5U);
}

TEST(EcsFrameExtractionValidation,
     SceneOnlySkyboxReplacementRearmsOnReappearanceAndWaitsForAcceptedFrame)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    const ECS::SceneRuntimeId runtime{148};
    const auto first = ECS::EntityHandle::Create(31, 1);
    const auto second = ECS::EntityHandle::Create(32, 1);
    const auto extract = [&](uint64 sequence, ECS::EntityHandle entity)
    {
        return extractor.Extract(MakeInput(resolver, sequence),
                                 MakeSkyboxOutput(runtime, sequence, entity));
    };
    ASSERT_TRUE(extract(1, first).IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted));
    ASSERT_TRUE(extractor.SubmitRetirementBarrier(MakeBarrier(
        runtime, 713, {{first, EcsRenderSceneRetainedMemberType::Skybox}})).IsAccepted());

    for (uint64 sequence : {2u, 4u})
    {
        const auto replacement = extract(sequence, second);
        ASSERT_TRUE(replacement.IsComplete());
        ASSERT_NE(replacement.sceneUpdate, nullptr);
        EXPECT_FALSE(replacement.sceneUpdate->fullReset);
        const auto sceneOnly = extractor.ResolveLastPublication(
            EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame);
        ASSERT_TRUE(sceneOnly.resolvedCandidate);
        EXPECT_TRUE(sceneOnly.Empty());

        const bool reappears = sequence == 2;
        const auto reset = extract(sequence + 1, reappears ? first : second);
        ASSERT_TRUE(reset.IsComplete());
        ASSERT_NE(reset.sceneUpdate, nullptr);
        EXPECT_TRUE(reset.sceneUpdate->fullReset);
        const auto result = extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
        if (reappears)
        {
            EXPECT_TRUE(result.Empty());
            continue;
        }
        ASSERT_EQ(result.bindingCount, 1U);
        EXPECT_EQ(result.bindings[0].correlation.value, 713U);
        EXPECT_EQ(result.bindings[0].targetSceneRevision, 4U);
        EXPECT_EQ(result.bindings[0].minimumFrameSequence, 5U);
    }
    ASSERT_TRUE(extract(6, second).IsFrameOnly());
    EXPECT_TRUE(extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted).Empty());
}

TEST(EcsFrameExtractionValidation,
     HiddenMeshDoesNotResolveGpuAssetsAndRemovesAnAcceptedPrimitive)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    const ECS::SceneRuntimeId runtime{146};

    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 1),
                                  MakeBridgeOutput(runtime, 1))
                    .IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::Accepted));

    FrozenSceneSnapshot hiddenSnapshot = MakeSnapshot(runtime, 2);
    ASSERT_EQ(hiddenSnapshot.meshes.size(), 1u);
    hiddenSnapshot.meshes.front().visibility.visible = false;
    EcsFrozenSceneBridgeOutput hiddenOutput;
    ASSERT_TRUE(EcsFrozenSceneBridge{}.Build(hiddenSnapshot, hiddenOutput));
    ASSERT_TRUE(hiddenOutput.renderProxies.primitives.empty());

    // If extraction attempted to resolve the hidden mesh this candidate would
    // fail. Its absence must instead produce the reliable retained-state Remove.
    resolver.rejectedAssetId = 101;
    EcsFrameExtractionResult hidden =
        extractor.Extract(MakeInput(resolver, 2), hiddenOutput);
    ASSERT_TRUE(hidden.IsComplete());
    ASSERT_NE(hidden.sceneUpdate, nullptr);
    ASSERT_EQ(hidden.sceneUpdate->primitives.size(), 1u);
    EXPECT_EQ(hidden.sceneUpdate->primitives.front().operation,
              RenderSceneMutationOperation::Remove);
}

TEST(EcsFrameExtractionValidation,
     FullResetOmissionSatisfiesAConfirmedEcsRetirementBarrier)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    const ECS::SceneRuntimeId firstRuntime{151};
    const ECS::SceneRuntimeId secondRuntime{152};
    const EcsRenderSceneRetirementMember meshMember{
        ECS::EntityHandle::Create(11, 1),
        EcsRenderSceneRetainedMemberType::Mesh};

    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 1),
                                  MakeBridgeOutput(firstRuntime, 1))
                    .IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::Accepted));
    ASSERT_TRUE(extractor.SubmitRetirementBarrier(
                    MakeBarrier(firstRuntime, 721, {meshMember}))
                    .IsAccepted());

    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 2),
                                  MakeBridgeOutput(secondRuntime, 1))
                    .IsComplete());
    const EcsRenderSceneRetirementResolution resolution =
        extractor.ResolveLastPublication(EcsFramePublicationDisposition::Accepted);
    ASSERT_EQ(resolution.bindingCount, 1U);
    EXPECT_EQ(resolution.bindings[0].correlation.value, 721U);
    EXPECT_EQ(resolution.bindings[0].targetSceneRevision, 2U);
    EXPECT_EQ(resolution.bindings[0].minimumFrameSequence, 2U);
}

TEST(EcsFrameExtractionValidation,
     RetirementBarrierRejectsNeverPublishedMismatchedPendingDuplicateAndCapacity)
{
    TestAssetResolver resolver = MakeResolver();
    EcsFrameExtractor extractor;
    const ECS::SceneRuntimeId runtime{161};
    const EcsRenderSceneRetirementMember meshMember{
        ECS::EntityHandle::Create(11, 1),
        EcsRenderSceneRetainedMemberType::Mesh};
    const EcsRenderSceneRetirementMember neverPublishedMember{
        ECS::EntityHandle::Create(99, 1),
        EcsRenderSceneRetainedMemberType::Mesh};

    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 1),
                                  MakeBridgeOutput(runtime, 1))
                    .IsComplete());
    ASSERT_TRUE(extractor.ResolveLastPublication(
        EcsFramePublicationDisposition::Accepted));
    EXPECT_EQ(extractor.SubmitRetirementBarrier(
                  MakeBarrier(runtime, 730, {neverPublishedMember}))
                  .code,
              EcsRenderSceneRetirementBarrierSubmitCode::NeverPublishedIdentity);
    EXPECT_EQ(extractor.SubmitRetirementBarrier(
                  MakeBarrier(ECS::SceneRuntimeId{162}, 731, {meshMember}))
                  .code,
              EcsRenderSceneRetirementBarrierSubmitCode::SceneRuntimeMismatch);

    ASSERT_TRUE(extractor.SubmitRetirementBarrier(
                    MakeBarrier(runtime, 732, {meshMember}))
                    .IsAccepted());
    EXPECT_EQ(extractor.SubmitRetirementBarrier(
                  MakeBarrier(runtime, 732, {meshMember}))
                  .code,
              EcsRenderSceneRetirementBarrierSubmitCode::DuplicateCorrelation);
    for (uint64 correlation = 733;
         correlation < 733 + RVX_ECS_RENDER_SCENE_RETIREMENT_MAX_BINDINGS - 1;
         ++correlation)
    {
        ASSERT_TRUE(extractor.SubmitRetirementBarrier(
                        MakeBarrier(runtime, correlation, {meshMember}))
                        .IsAccepted());
    }
    EXPECT_EQ(extractor.SubmitRetirementBarrier(
                  MakeBarrier(runtime, 900, {meshMember}))
                  .code,
              EcsRenderSceneRetirementBarrierSubmitCode::CapacityExceeded);

    ASSERT_TRUE(extractor.Extract(MakeInput(resolver, 2),
                                  MakeBridgeOutput(runtime, 2))
                    .IsComplete());
    EXPECT_EQ(extractor.SubmitRetirementBarrier(
                  MakeBarrier(runtime, 901, {meshMember}))
                  .code,
              EcsRenderSceneRetirementBarrierSubmitCode::PublicationPending);
}

TEST(EcsFrameExtractionValidation, NumericPoisoningFailsClosedForEveryEcsSourceKind)
{
    TestAssetResolver resolver = MakeResolver();
    const ECS::SceneRuntimeId runtime{171};
    const float32 nan = std::numeric_limits<float32>::quiet_NaN();
    const float32 infinity = std::numeric_limits<float32>::infinity();

    EcsFrozenSceneBridgeOutput poisonedCamera = MakeBridgeOutput(runtime, 1);
    poisonedCamera.cameras[0].view.viewMatrix[0].x = nan;
    EcsFrameExtractor cameraExtractor;
    EXPECT_FALSE(cameraExtractor.Extract(MakeInput(resolver, 1), poisonedCamera)
                     .IsComplete());

    EcsFrozenSceneBridgeOutput poisonedPrimitive = MakeBridgeOutput(runtime, 1);
    poisonedPrimitive.renderProxies.primitives[0].bounds.GetMax().x = nan;
    EcsFrameExtractor primitiveExtractor;
    EXPECT_FALSE(primitiveExtractor.Extract(MakeInput(resolver, 1), poisonedPrimitive)
                     .IsComplete());

    EcsFrozenSceneBridgeOutput poisonedLight = MakeBridgeOutput(runtime, 1);
    poisonedLight.lightValues[0].proxy.intensity = infinity;
    EcsFrameExtractor lightExtractor;
    EXPECT_FALSE(lightExtractor.Extract(MakeInput(resolver, 1), poisonedLight)
                     .IsComplete());

    EcsFrozenSceneBridgeOutput poisonedSky =
        MakeBridgeOutput(runtime, 1, false, true);
    poisonedSky.skyboxes[0].exposure = nan;
    EcsFrameExtractor skyAndEnvironmentExtractor;
    EXPECT_FALSE(skyAndEnvironmentExtractor
                     .Extract(MakeInput(resolver, 1), poisonedSky)
                     .IsComplete());
}

TEST(EcsFrameExtractionValidation,
     RejectsFeatureChannelHeadersThatDisagreeWithTheirOuterFrozenSource)
{
    TestAssetResolver resolver = MakeResolver();
    const ECS::SceneRuntimeId runtime{181};
    const auto expectInvalid = [&](const auto& mutate)
    {
        FrozenSceneSnapshot snapshot = MakeSnapshot(runtime, 1);
        AddTypedFeatureSources(snapshot);
        EcsFrozenSceneBridgeOutput output;
        ASSERT_TRUE(EcsFrozenSceneBridge{}.Build(snapshot, output));
        mutate(output);

        EcsFrameExtractor extractor;
        const EcsFrameExtractionResult result =
            extractor.Extract(MakeInput(resolver, 1), output);
        EXPECT_EQ(result.code, EcsFrameExtractionResultCode::InvalidBridgeOutput);
        EXPECT_EQ(result.frameV5, nullptr);
    };

    expectInvalid([](EcsFrozenSceneBridgeOutput& output)
    {
        output.particles.front().state.header.source.entitySlot++;
    });
    expectInvalid([](EcsFrozenSceneBridgeOutput& output)
    {
        output.water.front().state.header.schemaVersion++;
    });
    expectInvalid([](EcsFrozenSceneBridgeOutput& output)
    {
        output.terrain.front().payloadRevision++;
    });
}
