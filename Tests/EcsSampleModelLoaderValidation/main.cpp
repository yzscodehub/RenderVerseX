#include "AnimationSceneAdapters/ECS/EcsAnimationAssetService.h"
#include "Core/Log.h"
#include "Engine/ECS/IWorldEcsRuntimeServices.h"
#include "ResourceSceneAdapters/ECS/EcsEnvironmentLoadCoordinator.h"
#include "Samples/SampleModelLoader.h"

#include <gtest/gtest.h>

#include <limits>
#include <map>
#include <span>
#include <utility>
#include <vector>

namespace
{
    using namespace RVX;

    class LogEnvironment final : public ::testing::Environment
    {
    public:
        void SetUp() override { Log::Initialize(); }
        void TearDown() override { Log::Shutdown(); }
    };

    [[maybe_unused]] const auto* const g_logEnvironment =
        ::testing::AddGlobalTestEnvironment(new LogEnvironment());

    Resource::ResourceContentIdentity MakeIdentity()
    {
        Resource::ResourceContentIdentity identity;
        identity.schemaVersion = Resource::RVX_RESOURCE_CONTENT_IDENTITY_SCHEMA_VERSION;
        identity.domain = Resource::ResourceContentIdentityDomain::CookedArtifact;
        identity.scope = Resource::ResourceContentIdentityScope::DependencyClosure;
        identity.algorithm = Resource::ResourceContentHashAlgorithm::SHA256;
        identity.digest = "c20da18f79ec48a49e720d6fd6f23c1cf2f0a3b7f2ecaaed53477732d0500f4c";
        identity.byteCount = 321;
        identity.fileCount = 4;
        return identity;
    }

    class RecordingWorldServices : public IWorldEcsRuntimeServices
    {
    public:
        [[nodiscard]] ResourceSceneAdapters::EcsModelAssetLoadRef RequestModel(
            ResourceSceneAdapters::EcsModelAssetLoadDesc desc,
            std::string& outError) override
        {
            outError.clear();
            m_requests.push_back(desc);
            const auto handle = m_handles.Allocate();
            ResourceSceneAdapters::EcsSceneAssetLoadStatus status;
            status.request.assetKey = Resource::MakeAssetKey(
                desc.path,
                Resource::ResourceType::Model,
                desc.resourceOptions.importOptionsHash,
                desc.resourceOptions.platformProfileHash,
                desc.resourceOptions.loaderSchemaVersion,
                desc.resourceOptions.expectedContentIdentity);
            status.request.options = desc.resourceOptions;
            status.assetKey = status.request.assetKey;
            status.sceneRuntimeId = desc.expectedSceneRuntimeId;
            m_statuses.emplace(handle, std::move(status));
            return {.sceneRuntimeId = desc.expectedSceneRuntimeId, .handle = handle};
        }

        [[nodiscard]] bool CancelModel(
            ResourceSceneAdapters::EcsModelAssetLoadRef request) override
        {
            const auto status = m_statuses.find(request.handle);
            if (!request.IsValid() || status == m_statuses.end() ||
                status->second.sceneRuntimeId != request.sceneRuntimeId || !m_cancelResult)
            {
                return false;
            }
            status->second.state = ResourceSceneAdapters::EcsSceneAssetLoadState::Retiring;
            return true;
        }

        [[nodiscard]] std::optional<ResourceSceneAdapters::EcsSceneAssetLoadStatus>
        GetModelStatus(ResourceSceneAdapters::EcsModelAssetLoadRef request) const override
        {
            ++statusQueries;
            const auto status = m_statuses.find(request.handle);
            return request.IsValid() && status != m_statuses.end() &&
                           status->second.sceneRuntimeId == request.sceneRuntimeId
                       ? std::optional<ResourceSceneAdapters::EcsSceneAssetLoadStatus>(
                             status->second)
                       : std::nullopt;
        }

        mutable uint32 statusQueries = 0;
        mutable uint32 stateQueries = 0;

        [[nodiscard]] std::optional<ResourceSceneAdapters::EcsSceneAssetLoadStateSnapshot>
        GetModelState(ResourceSceneAdapters::EcsModelAssetLoadRef request) const override
        {
            ++stateQueries;
            const auto status = m_statuses.find(request.handle);
            if (!request.IsValid() || status == m_statuses.end() ||
                status->second.sceneRuntimeId != request.sceneRuntimeId)
                return std::nullopt;
            return ResourceSceneAdapters::EcsSceneAssetLoadStateSnapshot::FromStatus(status->second);
        }

        [[nodiscard]] ResourceSceneAdapters::EcsEnvironmentLoadRef RequestEnvironment(
            ResourceSceneAdapters::EcsEnvironmentLoadDesc,
            std::string& outError) override
        {
            outError = "Environment is outside this model-loader test service.";
            return {};
        }

        [[nodiscard]] bool CancelEnvironment(
            ResourceSceneAdapters::EcsEnvironmentLoadRef) override
        {
            return false;
        }

        [[nodiscard]] std::optional<ResourceSceneAdapters::EcsEnvironmentLoadStatus>
        GetEnvironmentStatus(ResourceSceneAdapters::EcsEnvironmentLoadRef) const override
        {
            return std::nullopt;
        }

        [[nodiscard]] AnimationSceneAdapters::EcsAnimationAssetLoadRef RequestAnimation(
            AnimationSceneAdapters::EcsAnimationAssetLoadDesc,
            std::string& outError) override
        {
            outError = "Animation is outside this model-loader test service.";
            return {};
        }

        [[nodiscard]] bool CancelAnimation(
            AnimationSceneAdapters::EcsAnimationAssetLoadRef) override
        {
            return false;
        }

        [[nodiscard]] std::optional<AnimationSceneAdapters::EcsAnimationAssetLoadStatus>
        GetAnimationStatus(AnimationSceneAdapters::EcsAnimationAssetLoadRef) const override
        {
            return std::nullopt;
        }

        [[nodiscard]] AnimationSceneAdapters::EcsAnimationBindingPreparationResult
        PrepareCompatibleAnimationBinding(
            AnimationSceneAdapters::EcsAnimationAssetLoadRef,
            SceneECS::SceneEntityRef,
            uint32) override
        {
            return {};
        }

        [[nodiscard]] WorldEcsAnimationPhysicsBindingResult
        BindAnimationRootMotionPhysics(SceneECS::SceneEntityRef) override
        {
            return {};
        }

        [[nodiscard]] WorldEcsRuntimeServicesDiagnostics GetRuntimeDiagnostics() const override
        {
            return {};
        }

        void SetStatus(ResourceSceneAdapters::EcsModelAssetLoadRef request,
                       ResourceSceneAdapters::EcsSceneAssetLoadStatus status)
        {
            ASSERT_TRUE(request.IsValid());
            m_statuses.insert_or_assign(request.handle, std::move(status));
        }

        void Retire(ResourceSceneAdapters::EcsModelAssetLoadRef request)
        {
            m_statuses.erase(request.handle);
            ASSERT_TRUE(m_handles.TryFree(request.handle));
        }

        void SetCancelResult(bool value) noexcept { m_cancelResult = value; }

        [[nodiscard]] const std::vector<ResourceSceneAdapters::EcsModelAssetLoadDesc>&
        GetRequests() const
        {
            return m_requests;
        }

    private:
        HandlePool<ResourceSceneAdapters::EcsSceneAssetLoadHandle> m_handles;
        std::map<ResourceSceneAdapters::EcsSceneAssetLoadHandle,
                 ResourceSceneAdapters::EcsSceneAssetLoadStatus> m_statuses;
        std::vector<ResourceSceneAdapters::EcsModelAssetLoadDesc> m_requests;
        bool m_cancelResult = true;
    };

    class GroupedWorldServices final : public RecordingWorldServices
    {
    public:
        [[nodiscard]] bool GroupModelActivation(
            std::span<const ResourceSceneAdapters::EcsModelAssetLoadRef> requests,
            std::string& outError) override
        {
            outError.clear();
            group.assign(requests.begin(), requests.end());
            return true;
        }

        std::vector<ResourceSceneAdapters::EcsModelAssetLoadRef> group;
    };

    SceneECS::LocalTransform MakeTranslation(float32 x)
    {
        SceneECS::LocalTransform transform;
        transform.translation = {x, 0.0f, 0.0f};
        return transform;
    }

    LoadedSampleModel MakeBoundModel(const SceneECS::SceneEcsRuntime& scene,
                                     ECS::EntityHandle root,
                                     ECS::EntityHandle member)
    {
        LoadedSampleModel model;
        model.request = {.sceneRuntimeId = scene.GetSceneRuntimeId(),
                         .handle = ResourceSceneAdapters::EcsSceneAssetLoadHandle::Create(1, 1)};
        model.status.sceneRuntimeId = model.request.sceneRuntimeId;
        model.status.rootEntity = root;
        model.status.members = {root, member};
        model.status.modelMetadata.sourceModelAssetId = {.value = 7001};
        model.status.state = ResourceSceneAdapters::EcsSceneAssetLoadState::CPUReadyHidden;
        return model;
    }
} // namespace

TEST(EcsSampleModelLoaderValidation, GroupForwardsCatalogRequestsInDeclaredOrderWithoutReplacingLiveHandles)
{
    SceneECS::SceneEcsRuntime scene;
    GroupedWorldServices services;
    SampleAssetRegistry registry({
        {.id = "a", .kind = SampleAssetKind::Model, .resolvedPath = "a.ecsmodel"},
        {.id = "b", .kind = SampleAssetKind::Model, .resolvedPath = "b.ecsmodel"},
    });
    SampleModelLoader loader(services, scene, registry);
    const std::vector<std::string> ids{"b", "a"};
    std::vector<LoadedSampleModel> models;
    std::string error;
    EXPECT_FALSE(loader.RequestGroupByAssetId(std::span(ids).first(1), models, error));
    EXPECT_TRUE(services.GetRequests().empty());
    ASSERT_TRUE(loader.RequestGroupByAssetId(ids, models, error)) << error;
    ASSERT_EQ(services.group.size(), 2u);
    ASSERT_EQ(models.size(), 2u);
    EXPECT_EQ(models[0].resourcePath, "b.ecsmodel");
    EXPECT_EQ(models[1].resourcePath, "a.ecsmodel");
    for (size_t i = 0; i < models.size(); ++i)
    {
        EXPECT_EQ(services.group[i], models[i].request);
        EXPECT_EQ(models[i].request.sceneRuntimeId, scene.GetSceneRuntimeId());
    }
    EXPECT_FALSE(loader.RequestGroupByAssetId(ids, models, error));
    EXPECT_EQ(services.GetRequests().size(), 2u);
    for (auto& model : models)
        EXPECT_TRUE(loader.Cancel(model));
}

TEST(EcsSampleModelLoaderValidation, RejectedGroupCancelsOnlyAcquiredRequestsAndRetainsUncancelledHandles)
{
    SceneECS::SceneEcsRuntime scene;
    RecordingWorldServices services;
    SampleAssetRegistry registry({
        {.id = "a", .kind = SampleAssetKind::Model, .resolvedPath = "a.ecsmodel"},
        {.id = "b", .kind = SampleAssetKind::Model, .resolvedPath = "b.ecsmodel"},
    });
    SampleModelLoader loader(services, scene, registry);
    std::vector<LoadedSampleModel> models;
    std::string error;
    const std::vector<std::string> incomplete{"a", "missing"};
    EXPECT_FALSE(loader.RequestGroupByAssetId(incomplete, models, error));
    EXPECT_FALSE(error.empty());
    EXPECT_TRUE(models.empty());
    EXPECT_EQ(services.GetRequests().size(), 1u);
    const std::vector<std::string> valid{"a", "b"};
    EXPECT_FALSE(loader.RequestGroupByAssetId(valid, models, error));
    EXPECT_NE(error.find("does not support"), std::string::npos);
    EXPECT_TRUE(models.empty());
    services.SetCancelResult(false);
    EXPECT_FALSE(loader.RequestGroupByAssetId(incomplete, models, error));
    ASSERT_EQ(models.size(), 1u);
    EXPECT_TRUE(models.front().request.IsValid());
    services.SetCancelResult(true);
    EXPECT_TRUE(loader.Cancel(models.front()));
}

TEST(EcsSampleModelLoaderValidation, ResidentPollSkipsCopiesOnlyForTheExactUnchangedRequest)
{
    using State = ResourceSceneAdapters::EcsSceneAssetLoadState;
    SceneECS::SceneEcsRuntime scene;
    RecordingWorldServices services;
    SampleModelLoader models(services, scene);
    std::string error;
    LoadedSampleModel model;
    ASSERT_TRUE(models.Request("resident.ecsmodel", model, error)) << error;
    auto status = model.status;
    status.state = State::FullyResident;
    status.request.state = Resource::ResourceLoadState::Ready;
    status.request.requestId =
        Resource::ResourceLoadOperationOwner::Create(status.assetKey).GetRequestId();
    ASSERT_TRUE(status.request.requestId.IsValid());
    status.request.subscriberCount = 1;
    status.modelMetadata.sourceModelAssetId = {.value = 27};
    status.entityMappings.resize(1024);
    services.SetStatus(model.request, status);
    models.PollReadiness(model);
    ASSERT_TRUE(model.IsFullyResident());
    const auto* mappings = model.status.entityMappings.data();
    const auto reads = services.statusQueries;
    for (int frame = 0; frame < 5; ++frame)
        models.PollReadiness(model);
    EXPECT_EQ(services.stateQueries, 5u);
    EXPECT_EQ(services.statusQueries, reads);
    EXPECT_EQ(model.status.entityMappings.data(), mappings);

    status.request.subscriberCount = 2;
    services.SetStatus(model.request, status);
    models.PollReadiness(model);
    EXPECT_EQ(services.statusQueries, reads + 1);
    EXPECT_EQ(model.status.request.subscriberCount, 2u);
    status.diagnostic = "changed after residency";
    services.SetStatus(model.request, status);
    models.PollReadiness(model);
    EXPECT_EQ(model.status.diagnostic, status.diagnostic);
    status.diagnostic.clear();
    services.SetStatus(model.request, status);
    models.PollReadiness(model);
    EXPECT_TRUE(model.status.diagnostic.empty());
    status.request.cancellationRequested = true;
    services.SetStatus(model.request, status);
    models.PollReadiness(model);
    EXPECT_TRUE(model.status.request.cancellationRequested);
    status.request.cancellationRequested = false;
    services.SetStatus(model.request, status);
    models.PollReadiness(model);
    ASSERT_FALSE(model.status.request.cancellationRequested);

    // Another generation can share the same underlying resource operation.
    const auto old = model.request;
    services.Retire(old);
    const auto replacement = services.RequestModel(
        {.path = "resident.ecsmodel", .expectedSceneRuntimeId = scene.GetSceneRuntimeId()}, error);
    ASSERT_EQ(old.handle.GetIndex(), replacement.handle.GetIndex());
    ASSERT_NE(old.handle, replacement.handle);
    status.entityMappings.resize(1);
    services.SetStatus(replacement, status);
    LoadedSampleModel stale = model;
    model.request = replacement;
    models.PollReadiness(model);
    EXPECT_EQ(model.status.entityMappings.size(), 1u);
    models.PollReadiness(stale);
    EXPECT_EQ(stale.status.state, State::Failed);
    EXPECT_EQ(stale.status.request.error.code, Resource::ResourceLoadErrorCode::InvalidRequest);

    const auto legacy = services.IWorldEcsRuntimeServices::GetModelState(replacement);
    ASSERT_TRUE(legacy);
    EXPECT_FALSE(legacy->canReuseResidentStatus);
    ASSERT_TRUE(services.CancelModel(replacement));
    models.PollReadiness(model);
    EXPECT_EQ(model.status.state, State::Retiring);
    status.state = State::DeviceLost;
    status.diagnostic = "lost";
    services.SetStatus(replacement, status);
    models.PollReadiness(model);
    EXPECT_EQ(model.status.state, State::DeviceLost);
    EXPECT_EQ(model.status.diagnostic, "lost");
}

TEST(EcsSampleModelLoaderValidation,
     CatalogIdentityStatusAdditionalInstanceAndCancellationStayValueOnly)
{
    SceneECS::SceneEcsRuntime scene;
    RecordingWorldServices services;
    const Resource::ResourceContentIdentity identity = MakeIdentity();
    SampleAssetRegistry registry({
        {.id = "model",
         .kind = SampleAssetKind::Model,
         .resolvedPath = "catalog-model.ecsmodel",
         .contentIdentity = identity},
        {.id = "environment",
         .kind = SampleAssetKind::Environment,
         .resolvedPath = "wrong-kind.hdr"},
    });
    SampleModelLoader models(services, scene, registry);

    LoadedSampleModel rejected;
    std::string error;
    EXPECT_FALSE(models.RequestByAssetId("missing", rejected, error));
    EXPECT_FALSE(models.RequestByAssetId("environment", rejected, error));
    EXPECT_TRUE(services.GetRequests().empty());

    LoadedSampleModel source;
    ASSERT_TRUE(models.RequestByAssetId("model", source, error)) << error;
    ASSERT_EQ(services.GetRequests().size(), 1u);
    const auto& firstRequest = services.GetRequests().front();
    EXPECT_EQ(firstRequest.expectedSceneRuntimeId, scene.GetSceneRuntimeId());
    EXPECT_EQ(firstRequest.resourceOptions.expectedContentIdentity, identity);

    auto sourceStatus = *services.GetModelStatus(source.request);
    sourceStatus.state = ResourceSceneAdapters::EcsSceneAssetLoadState::CPUReadyHidden;
    sourceStatus.modelMetadata = {
        .sourceModelAssetId = {.value = 101},
        .sourceNodeCount = 7,
        .meshAssetIds = {{.value = 201}, {.value = 202}},
        .materialAssetIds = {{.value = 301}},
        .streamingTextureAssetIds = {{.value = 401}, {.value = 402}},
        .animationAssetId = {.value = 501},
        .contentVerificationReceipt = {
            .status = Resource::ResourceContentVerificationStatus::Verified,
            .expected = identity,
            .observed = identity,
        },
    };
    services.SetStatus(source.request, sourceStatus);
    const auto refreshed = models.UpdateReadiness(source);
    EXPECT_TRUE(source.IsCPUReady());
    EXPECT_EQ(refreshed.modelMetadata.sourceModelAssetId.value, 101u);
    EXPECT_EQ(refreshed.modelMetadata.sourceNodeCount, 7u);
    EXPECT_EQ(refreshed.modelMetadata.meshAssetIds.size(), 2u);
    EXPECT_EQ(refreshed.modelMetadata.materialAssetIds.front().value, 301u);
    EXPECT_EQ(refreshed.modelMetadata.streamingTextureAssetIds.back().value, 402u);
    EXPECT_EQ(refreshed.modelMetadata.animationAssetId.value, 501u);
    const auto receipt = models.GetContentVerificationReceipt(source.sourcePath);
    ASSERT_TRUE(receipt.has_value());
    EXPECT_TRUE(receipt->IsVerified());

    LoadedSampleModel additional;
    ASSERT_TRUE(models.RequestAdditionalInstance(source, additional, error)) << error;
    ASSERT_EQ(services.GetRequests().size(), 2u);
    EXPECT_EQ(services.GetRequests()[1].path, sourceStatus.request.assetKey.canonicalPath);
    EXPECT_EQ(services.GetRequests()[1].resourceOptions.expectedContentIdentity, identity);

    SampleModelCancellation cancellation;
    ASSERT_TRUE(models.CancelForRetirement(additional, cancellation));
    EXPECT_TRUE(cancellation.IsValid());
    EXPECT_TRUE(models.QueryRetirementStatus(cancellation).has_value());
    services.Retire(cancellation.request);
    EXPECT_TRUE(models.IsRetirementComplete(cancellation));

    LoadedSampleModel retry;
    ASSERT_TRUE(models.RequestAdditionalInstance(source, retry, error)) << error;
    EXPECT_EQ(services.GetRequests().size(), 3u);
}

TEST(EcsSampleModelLoaderValidation,
     PackageOnlyCatalogModelsRejectSourcePathsAndNonCookedIdentitiesBeforeIO)
{
    SceneECS::SceneEcsRuntime scene;
    RecordingWorldServices services;
    const Resource::ResourceContentIdentity cookedIdentity = MakeIdentity();

    SampleAssetRegistry sourcePathRegistry({
        {.id = "package-only-model",
         .kind = SampleAssetKind::Model,
         .resolvedPath = "models/source.gltf",
         .contentIdentity = cookedIdentity,
         .packageOnly = true},
    });
    SampleModelLoader sourcePathLoader(services, scene, sourcePathRegistry);
    LoadedSampleModel rejectedSourcePath;
    std::string error;
    EXPECT_FALSE(sourcePathLoader.RequestByAssetId(
        "package-only-model", rejectedSourcePath, error));
    EXPECT_NE(error.find("CookedArtifact .rva"), std::string::npos);
    EXPECT_TRUE(services.GetRequests().empty());

    Resource::ResourceContentIdentity sourceIdentity = cookedIdentity;
    sourceIdentity.domain = Resource::ResourceContentIdentityDomain::Source;
    SampleAssetRegistry sourceIdentityRegistry({
        {.id = "package-only-model",
         .kind = SampleAssetKind::Model,
         .resolvedPath = "cooked/models/model.rva",
         .contentIdentity = sourceIdentity,
         .packageOnly = true},
    });
    SampleModelLoader sourceIdentityLoader(
        services, scene, sourceIdentityRegistry);
    LoadedSampleModel rejectedSourceIdentity;
    error.clear();
    EXPECT_FALSE(sourceIdentityLoader.RequestByAssetId(
        "package-only-model", rejectedSourceIdentity, error));
    EXPECT_NE(error.find("CookedArtifact .rva"), std::string::npos);
    EXPECT_TRUE(services.GetRequests().empty());

    SampleAssetRegistry cookedRegistry({
        {.id = "package-only-model",
         .kind = SampleAssetKind::Model,
         .resolvedPath = "cooked/models/model.rva",
         .contentIdentity = cookedIdentity,
         .packageOnly = true},
    });
    SampleModelLoader cookedLoader(services, scene, cookedRegistry);
    LoadedSampleModel accepted;
    error.clear();
    ASSERT_TRUE(cookedLoader.RequestByAssetId(
        "package-only-model", accepted, error)) << error;
    ASSERT_EQ(services.GetRequests().size(), 1u);
    EXPECT_EQ(services.GetRequests().front().path, "cooked/models/model.rva");
    EXPECT_EQ(services.GetRequests().front().resourceOptions.expectedContentIdentity,
              cookedIdentity);
}

TEST(EcsSampleModelLoaderValidation,
     ImmediateLocalBoundsValidateMemberIdentityAndDoNotReadVisibilityOrResolvedTransforms)
{
    SceneECS::SceneEcsRuntime scene;
    SceneECS::RuntimeEntityDesc rootDesc;
    rootDesc.localTransform = MakeTranslation(10.0f);
    const ECS::EntityHandle root = scene.CreateEntity(rootDesc);
    SceneECS::RuntimeEntityDesc childDesc;
    childDesc.localTransform = MakeTranslation(1.0f);
    childDesc.bounds = {.center = Vec3(0.0f), .extents = Vec3(1.0f)};
    const ECS::EntityHandle child = scene.CreateEntity(childDesc);
    ASSERT_TRUE(root.IsValid());
    ASSERT_TRUE(child.IsValid());
    ASSERT_EQ(scene.Reparent(child, root), SceneECS::ReparentResult::Applied);
    ASSERT_TRUE(scene.AddFragment<SceneECS::Mesh>(
        child, {.meshAssetId = {.value = 41}, .submeshCount = 1}));
    ASSERT_TRUE(scene.AddFragment<SceneECS::Visibility>(child, {.visible = false}));

    LoadedSampleModel model = MakeBoundModel(scene, root, child);
    AABB bounds;
    ASSERT_TRUE(TryComputeSampleModelRenderableWorldBounds(model, scene, bounds));
    EXPECT_EQ(bounds.GetMin(), Vec3(10.0f, -1.0f, -1.0f));
    EXPECT_EQ(bounds.GetMax(), Vec3(12.0f, 1.0f, 1.0f));

    // No Scene tick: the calculation must still observe the ancestor's current local write.
    ASSERT_TRUE(scene.SetLocalTransform(root, MakeTranslation(20.0f)));
    ASSERT_TRUE(TryComputeSampleModelRenderableWorldBounds(model, scene, bounds));
    EXPECT_EQ(bounds.GetMin(), Vec3(20.0f, -1.0f, -1.0f));
    EXPECT_EQ(bounds.GetMax(), Vec3(22.0f, 1.0f, 1.0f));

    LoadedSampleModel stale = model;
    stale.status.members[1] = ECS::EntityHandle::Invalid();
    EXPECT_FALSE(TryComputeSampleModelRenderableWorldBounds(stale, scene, bounds));

    SceneECS::SceneEcsRuntime foreignScene;
    LoadedSampleModel foreign = model;
    foreign.request.sceneRuntimeId = foreignScene.GetSceneRuntimeId();
    foreign.status.sceneRuntimeId = foreign.request.sceneRuntimeId;
    EXPECT_FALSE(TryComputeSampleModelRenderableWorldBounds(foreign, scene, bounds));

    // Corrupt only this test fixture through the Registry to prove defensive
    // detection of a ParentRelation cycle that public Scene APIs reject.
    ECS::Registry& registry = const_cast<ECS::Registry&>(scene.GetRegistry());
    ASSERT_TRUE(registry.Add<SceneECS::ParentRelation>(root, {.parent = child}));
    EXPECT_FALSE(TryComputeSampleModelRenderableWorldBounds(model, scene, bounds));

    SceneECS::SceneEcsRuntime missingFragmentScene;
    SceneECS::RuntimeEntityDesc missingDesc;
    missingDesc.bounds = {.center = Vec3(0.0f), .extents = Vec3(1.0f)};
    const ECS::EntityHandle missing = missingFragmentScene.CreateEntity(missingDesc);
    ASSERT_TRUE(missingFragmentScene.AddFragment<SceneECS::Mesh>(
        missing, {.meshAssetId = {.value = 43}, .submeshCount = 1}));
    LoadedSampleModel missingModel =
        MakeBoundModel(missingFragmentScene, missing, missing);
    ECS::Registry& missingRegistry =
        const_cast<ECS::Registry&>(missingFragmentScene.GetRegistry());
    ASSERT_TRUE(missingRegistry.Remove<SceneECS::Bounds>(missing));
    EXPECT_FALSE(TryComputeSampleModelRenderableWorldBounds(
        missingModel, missingFragmentScene, bounds));

    SceneECS::SceneEcsRuntime nonfiniteScene;
    SceneECS::RuntimeEntityDesc nonfiniteDesc;
    nonfiniteDesc.localTransform = MakeTranslation(0.0f);
    nonfiniteDesc.bounds = {.center = Vec3(0.0f), .extents = Vec3(1.0f)};
    const ECS::EntityHandle nonfinite = nonfiniteScene.CreateEntity(nonfiniteDesc);
    ASSERT_TRUE(nonfiniteScene.AddFragment<SceneECS::Mesh>(
        nonfinite, {.meshAssetId = {.value = 42}, .submeshCount = 1}));
    LoadedSampleModel nonfiniteModel =
        MakeBoundModel(nonfiniteScene, nonfinite, nonfinite);
    SceneECS::LocalTransform invalid = MakeTranslation(0.0f);
    invalid.translation.x = std::numeric_limits<float32>::quiet_NaN();
    ASSERT_TRUE(nonfiniteScene.SetLocalTransform(nonfinite, invalid));
    EXPECT_FALSE(TryComputeSampleModelRenderableWorldBounds(
        nonfiniteModel, nonfiniteScene, bounds));
}

TEST(EcsSampleModelLoaderValidation,
     RequestRefsRejectLiveOutputReplacementForeignStatusAndFailedCancellation)
{
    SceneECS::SceneEcsRuntime sceneA;
    SceneECS::SceneEcsRuntime sceneB;
    RecordingWorldServices servicesA;
    RecordingWorldServices servicesB;
    const Resource::ResourceContentIdentity identity = MakeIdentity();
    SampleAssetRegistry registry({
        {.id = "model",
         .kind = SampleAssetKind::Model,
         .resolvedPath = "identity-model.ecsmodel",
         .contentIdentity = identity},
    });
    SampleModelLoader modelsA(servicesA, sceneA, registry);
    SampleModelLoader modelsB(servicesB, sceneB, registry);

    LoadedSampleModel modelA;
    LoadedSampleModel modelB;
    std::string error;
    ASSERT_TRUE(modelsA.RequestByAssetId("model", modelA, error)) << error;
    ASSERT_TRUE(modelsB.RequestByAssetId("model", modelB, error)) << error;
    ASSERT_EQ(modelA.request.handle, modelB.request.handle);
    EXPECT_NE(modelA.request.sceneRuntimeId, modelB.request.sceneRuntimeId);

    const auto originalRequest = modelA.request;
    EXPECT_FALSE(modelsA.RequestByAssetId("model", modelA, error));
    EXPECT_EQ(modelA.request, originalRequest);
    EXPECT_EQ(servicesA.GetRequests().size(), 1u);

    LoadedSampleModel foreign = modelA;
    foreign.request = modelB.request;
    const auto foreignStatus = modelsA.UpdateReadiness(foreign);
    EXPECT_EQ(foreignStatus.state, ResourceSceneAdapters::EcsSceneAssetLoadState::Failed);
    EXPECT_EQ(foreign.request, modelB.request);

    servicesA.SetCancelResult(false);
    EXPECT_FALSE(modelsA.Cancel(modelA));
    EXPECT_EQ(modelA.request, originalRequest);
    servicesA.SetCancelResult(true);
    EXPECT_TRUE(modelsA.Cancel(modelA));
    EXPECT_FALSE(modelA.request.IsValid());
}
