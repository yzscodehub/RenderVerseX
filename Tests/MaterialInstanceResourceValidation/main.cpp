#include "Core/Log.h"
#include "Resource/PreparedResourceBundle.h"
#include "Resource/RenderUploadRequestBuilder.h"
#include "Resource/ResourceManager.h"
#include "Resource/Types/MaterialInstanceResource.h"
#include "Resource/Types/TextureResource.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace
{
    using namespace RVX;
    using namespace RVX::Resource;

    class PreparedMaterialLoader final : public IResourceLoader
    {
    public:
        explicit PreparedMaterialLoader(
            std::shared_ptr<Material>* retainedPrimarySource = nullptr,
            const MaterialTransportParameters* transport = nullptr)
            : m_retainedPrimarySource(retainedPrimarySource)
            , m_transport(transport)
        {
        }

        ResourceType GetResourceType() const override { return ResourceType::Material; }

        std::vector<std::string> GetSupportedExtensions() const override
        {
            return {".mat"};
        }

        bool Supports(
            const ResourceLoaderRequest& request) const noexcept override
        {
            return request.type == ResourceType::Material &&
                request.domain == ResourceLoadDomain::Source;
        }

        bool Prepare(const ResourceLoadPreparationContext& context,
                     PreparedResourceBundle& outBundle,
                     ResourceLoadError& outError) override
        {
            const bool alternate = context.requestedPath.find("alternate") != std::string::npos;
            auto* texture = new TextureResource();
            texture->SetId(GenerateResourceId(context.resourceIdentityPath + "#texture"));
            texture->SetPath(context.requestedPath + "#texture");
            texture->SetName(alternate ? "AlternateTexture" : "ParentTexture");
            TextureMetadata metadata;
            metadata.width = 1;
            metadata.height = 1;
            metadata.format = TextureFormat::RGBA8;
            texture->SetData(alternate
                                 ? std::vector<uint8>{32, 64, 255, 255}
                                 : std::vector<uint8>{255, 64, 32, 255},
                             metadata);

            auto* material = new MaterialResource();
            material->SetId(context.rootResourceId);
            material->SetPath(context.requestedPath);
            material->SetName(alternate ? "AlternateParent" : "PrimaryParent");
            auto source = std::make_shared<Material>(material->GetName());
            source->SetBaseColor(alternate ? Vec4{0.1f, 0.2f, 0.8f, 1.0f}
                                           : Vec4{0.8f, 0.2f, 0.1f, 1.0f});
            source->SetMetallicFactor(0.2f);
            source->SetRoughnessFactor(0.7f);
            TextureInfo baseTexture;
            baseTexture.texturePath = texture->GetPath();
            baseTexture.imageId = 0;
            source->SetBaseColorTexture(baseTexture);
            if (!alternate && m_retainedPrimarySource)
            {
                *m_retainedPrimarySource = source;
            }
            if (!material->SetMaterialData(std::move(source)) ||
                !material->SetTexture("albedo", ResourceHandle<TextureResource>(texture)))
            {
                outError = {ResourceLoadErrorCode::LoaderFailure,
                            "Prepared material refused its unpublished state."};
                return false;
            }

            if (m_transport && m_transport->flags)
            {
                auto definition = material->GetMaterialDefinition();
                definition.parameters.transport = *m_transport;
                definition.descriptor.parameterLayoutHash = GetMaterialParameterLayoutHash(definition.parameters);
                definition.descriptor.featureMask = GetMaterialFeatureMask(definition.parameters, definition.textureSlots);
                definition.descriptor.shadowPolicy = MaterialShadowPolicy::Receive;
                definition.textureSlots.front().rotation = 0.25f;
                if (!material->SetMaterialDefinition(definition))
                    return false;
            }
            if (!outBundle.AddDependency(ResourceHandle<IResource>(texture)) ||
                !outBundle.SetRoot(ResourceHandle<IResource>(material)))
            {
                outError = {ResourceLoadErrorCode::LoaderFailure,
                            "Prepared material bundle could not retain its dependency graph."};
                return false;
            }
            return true;
        }

    private:
        std::shared_ptr<Material>* m_retainedPrimarySource = nullptr;
        const MaterialTransportParameters* m_transport = nullptr;
    };

    class ForgedTextureResource final : public TextureResource
    {
    public:
        void ForceLoadedForValidation() { CommitLoadedState(); }
    };

    void ExpectCanonicalDefinitionMatchesCompatibilityProjection(
        const MaterialResource& resource)
    {
        const std::shared_ptr<const Material> compatibility = resource.GetMaterial();
        ASSERT_TRUE(compatibility);

        const MaterialDefinition& definition = resource.GetMaterialDefinition();
        const MaterialSourceData& parameters = definition.parameters;
        EXPECT_EQ(parameters.baseColorFactor, compatibility->GetBaseColor());
        EXPECT_FLOAT_EQ(parameters.metallicFactor,
                        compatibility->GetMetallicFactor());
        EXPECT_FLOAT_EQ(parameters.roughnessFactor,
                        compatibility->GetRoughnessFactor());
        EXPECT_FLOAT_EQ(parameters.normalScale,
                        compatibility->GetNormalScale());
        EXPECT_FLOAT_EQ(parameters.occlusionStrength,
                        compatibility->GetOcclusionStrength());
        EXPECT_EQ(parameters.emissiveColor, compatibility->GetEmissiveColor());
        EXPECT_FLOAT_EQ(parameters.emissiveStrength,
                        compatibility->GetEmissiveStrength());
        EXPECT_FLOAT_EQ(parameters.alphaCutoff, compatibility->GetAlphaCutoff());
        EXPECT_EQ(parameters.doubleSided, compatibility->IsDoubleSided());

        const MaterialWorkflow expectedWorkflow =
            parameters.workflow == MaterialSourceWorkflow::SpecularGlossiness
                ? MaterialWorkflow::SpecularGlossiness
                : parameters.workflow == MaterialSourceWorkflow::Unlit
                    ? MaterialWorkflow::Unlit
                    : MaterialWorkflow::MetallicRoughness;
        EXPECT_EQ(compatibility->GetWorkflow(), expectedWorkflow);

        const Material::AlphaMode expectedAlpha =
            parameters.alphaMode == MaterialSourceAlphaMode::Mask
                ? Material::AlphaMode::Mask
                : parameters.alphaMode == MaterialSourceAlphaMode::Blend
                    ? Material::AlphaMode::Blend
                    : Material::AlphaMode::Opaque;
        EXPECT_EQ(compatibility->GetAlphaMode(), expectedAlpha);
        EXPECT_EQ(definition.descriptor.cullMode,
                  parameters.doubleSided
                      ? MaterialCullMode::NoCull
                      : MaterialCullMode::Back);

        const auto baseColorSlot = std::find_if(
            definition.textureSlots.begin(), definition.textureSlots.end(),
            [](const MaterialTextureSlotDefinition& slot)
            {
                return slot.slot == MaterialTextureSlot::BaseColor;
            });
        ASSERT_NE(baseColorSlot, definition.textureSlots.end());
        const std::optional<TextureInfo>& baseColorTexture =
            compatibility->GetBaseColorTexture();
        ASSERT_TRUE(baseColorTexture.has_value());
        EXPECT_EQ(baseColorSlot->uvSet,
                  static_cast<uint8>(baseColorTexture->uvSet));
        EXPECT_EQ(baseColorSlot->offset, baseColorTexture->offset);
        EXPECT_EQ(baseColorSlot->scale, baseColorTexture->scale);
        EXPECT_FLOAT_EQ(baseColorSlot->rotation, baseColorTexture->rotation);
    }

    class MaterialInstanceResourceFixture : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            Log::Initialize();
            ResourceManagerConfig config;
            config.enableHotReload = false;
            ResourceManagerDependencies dependencies;
            std::string error;
            ASSERT_TRUE(dependencies.loaderCatalog.Add(
                std::make_unique<PreparedMaterialLoader>(&m_retainedPrimarySource, &m_transport), error)) << error;
            m_manager.Initialize(config, std::move(dependencies));
            m_primary = m_manager.Load<MaterialResource>("primary.mat");
            m_alternate = m_manager.Load<MaterialResource>("alternate.mat");
            ASSERT_TRUE(m_primary.IsValid());
            ASSERT_TRUE(m_alternate.IsValid());
            ASSERT_TRUE(m_primary.IsLoaded());
            ASSERT_TRUE(m_alternate.IsLoaded());
            m_manager.ProcessCompletedLoads();
        }

        void TearDown() override
        {
            if (m_manager.IsInitialized())
            {
                m_manager.Shutdown();
            }
            Log::Shutdown();
        }

        MaterialInstanceCreateResult Create(const std::string& key = "validation-instance")
        {
            return m_manager.CreateMaterialInstance(m_primary, key);
        }

        MaterialTransportParameters m_transport;
        ResourceManager m_manager;
        MaterialHandle m_primary;
        MaterialHandle m_alternate;
        std::shared_ptr<Material> m_retainedPrimarySource;
    };

    TEST(MaterialResourceValidation, OpaqueGlassFromGltfIsDrawnAfterTheScene)
    {
        auto glass = std::make_shared<Material>("Glass");
        glass->SetAlphaMode(Material::AlphaMode::Opaque);
        glass->SetTransmissionFactor(1.0f);
        glass->SetThicknessFactor(0.5f);
        MaterialResource resource;
        ASSERT_TRUE(resource.SetMaterialData(glass));
        const MaterialDefinition& definition = resource.GetMaterialDefinition();
        EXPECT_EQ(definition.descriptor.shadingModel, MaterialShadingModel::ThinTransmission);
        EXPECT_EQ(definition.descriptor.blendMode, MaterialBlendMode::AlphaBlend);
        EXPECT_EQ(definition.parameters.alphaMode, MaterialSourceAlphaMode::Blend);

        // The texture only scales the factor. Without one the surface stays solid.
        auto solid = std::make_shared<Material>("Solid");
        solid->SetThicknessFactor(0.5f);
        solid->SetIndexOfRefraction(1.8f);
        TextureInfo texture;
        texture.texturePath = "transmission.png";
        solid->SetTransmissionTexture(texture);
        MaterialResource other;
        ASSERT_TRUE(other.SetMaterialData(solid));
        EXPECT_EQ(other.GetMaterialDefinition().descriptor.shadingModel, MaterialShadingModel::StandardLit);
        EXPECT_EQ(other.GetMaterialDefinition().descriptor.blendMode, MaterialBlendMode::Opaque);
        EXPECT_FLOAT_EQ(other.GetMaterialDefinition().parameters.indexOfRefraction, 1.8f);
    }

    TEST_F(MaterialInstanceResourceFixture, ParentAndInstanceRemainIsolated)
    {
        const MaterialInstanceCreateResult created = Create();
        ASSERT_TRUE(created.receipt.Succeeded());
        ASSERT_TRUE(created.instance.IsValid());
        ASSERT_TRUE(created.instance.IsLoaded());
        EXPECT_EQ(created.instance->GetRevision(), 1u);
        EXPECT_NE(created.instance->GetMaterial().get(), m_primary->GetMaterial().get());

        MaterialInstancePatch patch;
        patch.baseColor = Vec4{0.3f, 0.4f, 0.5f, 1.0f};
        const MaterialInstanceMutationReceipt receipt =
            m_manager.UpdateMaterialInstance(created.instance, patch);
        EXPECT_EQ(receipt.code, MaterialInstanceMutationCode::Applied);
        EXPECT_EQ(receipt.revision, 2u);
        EXPECT_EQ(created.instance->GetBaseColor(), *patch.baseColor);
        EXPECT_NE(m_primary->GetBaseColor(), *patch.baseColor);
        EXPECT_FALSE(m_primary->SetMaterialData(std::make_shared<Material>("illegal")));
    }

    TEST_F(MaterialInstanceResourceFixture,
           RetainedLoaderMaterialCannotMutateCanonicalParentOrNewInstance)
    {
        ASSERT_TRUE(m_retainedPrimarySource);
        const Vec4 preparedBaseColor = m_primary->GetBaseColor();
        const std::shared_ptr<const Material> parentProjection = m_primary->GetMaterial();
        ASSERT_TRUE(parentProjection);
        EXPECT_NE(parentProjection.get(), m_retainedPrimarySource.get());

        m_retainedPrimarySource->SetBaseColor(Vec4{0.05f, 0.95f, 0.25f, 0.4f});
        m_retainedPrimarySource->SetMetallicFactor(0.9f);
        m_retainedPrimarySource->SetRoughnessFactor(0.1f);
        m_retainedPrimarySource->SetAlphaMode(Material::AlphaMode::Blend);

        EXPECT_EQ(m_primary->GetBaseColor(), preparedBaseColor);
        EXPECT_EQ(m_primary->GetMaterial().get(), parentProjection.get());
        ExpectCanonicalDefinitionMatchesCompatibilityProjection(*m_primary);

        const MaterialInstanceCreateResult created = Create("retained-source");
        ASSERT_TRUE(created.receipt.Succeeded());
        ASSERT_TRUE(created.instance.IsValid());
        EXPECT_NE(created.instance->GetMaterial().get(), m_retainedPrimarySource.get());
        EXPECT_EQ(created.instance->GetBaseColor(), preparedBaseColor);
        ExpectCanonicalDefinitionMatchesCompatibilityProjection(*created.instance);
    }

    TEST_F(MaterialInstanceResourceFixture, PatchIsTransactionalAndIdempotent)
    {
        const MaterialInstanceCreateResult created = Create();
        ASSERT_TRUE(created.receipt.Succeeded());

        const Vec4 before = created.instance->GetBaseColor();
        const uint64 beforeRevision = created.instance->GetRevision();
        MaterialInstancePatch invalid;
        invalid.roughnessFactor = std::numeric_limits<float>::quiet_NaN();
        MaterialInstanceMutationReceipt receipt =
            m_manager.UpdateMaterialInstance(created.instance, invalid);
        EXPECT_EQ(receipt.code, MaterialInstanceMutationCode::InvalidPatch);
        EXPECT_EQ(created.instance->GetRevision(), beforeRevision);
        EXPECT_EQ(created.instance->GetBaseColor(), before);

        MaterialInstancePatch staticPatch;
        staticPatch.alphaMode = MaterialAlphaMode::Blend;
        receipt = m_manager.UpdateMaterialInstance(created.instance, staticPatch);
        EXPECT_EQ(receipt.code, MaterialInstanceMutationCode::StaticPropertyImmutable);
        EXPECT_EQ(created.instance->GetRevision(), beforeRevision);

        MaterialInstancePatch update;
        update.metallicFactor = 0.8f;
        receipt = m_manager.UpdateMaterialInstance(created.instance, update);
        EXPECT_EQ(receipt.code, MaterialInstanceMutationCode::Applied);
        const uint64 updatedRevision = created.instance->GetRevision();
        receipt = m_manager.UpdateMaterialInstance(created.instance, update);
        EXPECT_EQ(receipt.code, MaterialInstanceMutationCode::NoChange);
        EXPECT_EQ(receipt.revision, updatedRevision);
    }

    TEST_F(MaterialInstanceResourceFixture,
           InstanceUpdatesKeepCanonicalDefinitionAndCompatibilityProjectionAligned)
    {
        const MaterialInstanceCreateResult created = Create();
        ASSERT_TRUE(created.receipt.Succeeded());
        ASSERT_TRUE(created.instance.IsValid());

        MaterialInstancePatch patch;
        patch.baseColor = Vec4{0.15f, 0.35f, 0.55f, 0.75f};
        patch.metallicFactor = 0.65f;
        patch.roughnessFactor = 0.45f;
        patch.normalScale = 1.5f;
        patch.occlusionStrength = 0.8f;
        patch.emissiveColor = Vec3{0.1f, 0.2f, 0.3f};
        patch.emissiveStrength = 2.0f;
        patch.alphaCutoff = 0.25f;
        patch.textureOverrides.emplace("albedo", m_alternate->GetAlbedoTexture());

        const MaterialInstanceMutationReceipt receipt =
            m_manager.UpdateMaterialInstance(created.instance, patch);
        ASSERT_EQ(receipt.code, MaterialInstanceMutationCode::Applied)
            << receipt.message;
        EXPECT_EQ(created.instance->GetAlbedoTexture().Get(),
                  m_alternate->GetAlbedoTexture().Get());
        ExpectCanonicalDefinitionMatchesCompatibilityProjection(*created.instance);
    }

    TEST_F(MaterialInstanceResourceFixture, TransportIdentitySurvivesClonePatchAndReplacementUpload)
    {
        m_transport.flags = RVX_MATERIAL_TRANSPORT_FIBER;
        m_transport.fiberAbsorption = {0.7f, 0.3f, 0.1f};
        m_transport.longitudinalRoughness = 0.21f;
        m_transport.azimuthalRoughness = 0.42f;
        const auto parent = m_manager.Load<MaterialResource>("authored.mat");
        ASSERT_TRUE(parent.IsLoaded());
        const auto original = parent->GetMaterialDefinition();
        const auto created = m_manager.CreateMaterialInstance(parent, "authored-instance");
        ASSERT_TRUE(created.receipt.Succeeded()) << created.receipt.message;
        ASSERT_TRUE(created.instance);
        EXPECT_EQ(created.instance->GetMaterialSourceData().transport, m_transport);

        MaterialInstancePatch patch;
        patch.roughnessFactor = 0.35f;
        patch.textureOverrides.emplace("normal", m_alternate->GetAlbedoTexture());
        ASSERT_EQ(m_manager.UpdateMaterialInstance(created.instance, patch).code,
                  MaterialInstanceMutationCode::Applied);
        EXPECT_EQ(created.instance->GetMaterialDefinition().textureSlots.size(), 2u);
        EXPECT_EQ(created.instance->GetMaterialSourceData().transport, m_transport);
        MaterialInstancePatch clear;
        clear.textureOverrides.emplace("normal", std::nullopt);
        ASSERT_EQ(m_manager.UpdateMaterialInstance(created.instance, clear).code,
                  MaterialInstanceMutationCode::Applied);
        const auto& value = created.instance->GetMaterialDefinition();
        EXPECT_EQ(value.descriptor.featureMask, original.descriptor.featureMask);
        EXPECT_EQ(value.descriptor.parameterLayoutHash, GetMaterialParameterLayoutHashV3());
        EXPECT_EQ(value.descriptor.shadowPolicy, MaterialShadowPolicy::Receive);
        EXPECT_EQ(value.parameters.transport, m_transport);
        EXPECT_FLOAT_EQ(value.parameters.roughnessFactor, 0.35f);
        EXPECT_FLOAT_EQ(parent->GetRoughnessFactor(), 0.7f);
        ASSERT_EQ(value.textureSlots.size(), 1u);
        EXPECT_FLOAT_EQ(value.textureSlots.front().rotation, 0.25f);

        const auto upload = RenderUploadRequestBuilder::Build(
            *created.instance, RenderResourceHandle{901u, 1u}, 5u,
            [](AssetId, RenderResourceKind) { return RenderResourceHandle{902u, 1u}; },
            RenderUploadPriority::Normal, created.instance->GetRevision(), RenderResourceContentOperation::Replace);
        ASSERT_EQ(upload.code, RenderUploadRequestBuildCode::Built);
        ASSERT_TRUE(upload.request);
        EXPECT_EQ(upload.request->GetSchemaVersion(), 5u);
        const auto& payload = std::get<MaterialUploadPayload>(upload.request->GetPayload());
        EXPECT_EQ(payload.sourceData.transport, m_transport);
        EXPECT_EQ(payload.staticDescriptor.featureMask, original.descriptor.featureMask);
        EXPECT_EQ(payload.staticDescriptor.shadowPolicy, original.descriptor.shadowPolicy);
        ASSERT_EQ(payload.textureBindings.size(), 1u);
        EXPECT_FLOAT_EQ(payload.textureBindings.front().rotation, 0.25f);

        MaterialResource prepared;
        ASSERT_TRUE(prepared.SetMaterialDefinition(original));
        EXPECT_FALSE(prepared.SetMaterialData(parent->GetMaterial()->Clone()));
        EXPECT_EQ(prepared.GetMaterialSourceData().transport, m_transport);
    }

    TEST_F(MaterialInstanceResourceFixture, PreparedTransportTextureChangesValidateBeforePublication)
    {
        MaterialResource prepared;
        prepared.SetId(501);
        auto original = m_primary->GetMaterialDefinition();
        original.parameters.transport.flags = RVX_MATERIAL_TRANSPORT_FIBER;
        original.parameters.transport.fiberAbsorption = {0.2f, 0.4f, 0.6f};
        original.descriptor.parameterLayoutHash = GetMaterialParameterLayoutHash(original.parameters);
        original.descriptor.featureMask = GetMaterialFeatureMask(original.parameters, original.textureSlots);
        original.textureSlots.front().rotation = 0.37f;
        ASSERT_TRUE(prepared.SetMaterialDefinition(original));
        ASSERT_TRUE(prepared.SetTexture("albedo", m_primary->GetAlbedoTexture()));
        const auto before = prepared.GetMaterial();
        for (const auto* name : {"transmission", "thickness", "clearcoat", "toon_ramp"})
        {
            SCOPED_TRACE(name);
            EXPECT_FALSE(prepared.SetTexture(name, m_alternate->GetAlbedoTexture()));
            EXPECT_FALSE(prepared.GetTexture(name));
            ASSERT_EQ(prepared.GetTextures().size(), 1u);
            EXPECT_EQ(prepared.GetAlbedoTexture().Get(), m_primary->GetAlbedoTexture().Get());
            EXPECT_EQ(prepared.GetMaterial(), before);
            const auto& value = prepared.GetMaterialDefinition();
            std::string error;
            EXPECT_TRUE(ValidateMaterialDefinition(value, error)) << error;
            EXPECT_EQ(value.descriptor.featureMask, original.descriptor.featureMask);
            EXPECT_EQ(value.descriptor.parameterLayoutHash, original.descriptor.parameterLayoutHash);
            EXPECT_EQ(value.parameters.transport, original.parameters.transport);
            EXPECT_EQ(value.parameters.textureFlags, original.parameters.textureFlags);
            ASSERT_EQ(value.textureSlots.size(), 1u);
            EXPECT_FLOAT_EQ(value.textureSlots.front().rotation, 0.37f);
        }
        ASSERT_TRUE(prepared.SetTexture("albedo", m_alternate->GetAlbedoTexture()));
        EXPECT_EQ(prepared.GetAlbedoTexture().Get(), m_alternate->GetAlbedoTexture().Get());
        EXPECT_FLOAT_EQ(prepared.GetMaterialDefinition().textureSlots.front().rotation, 0.37f);
        ASSERT_TRUE(prepared.SetTexture("albedo", {}));
        EXPECT_FALSE(prepared.GetAlbedoTexture());
        EXPECT_EQ(prepared.GetMaterialDefinition().descriptor.featureMask, original.descriptor.featureMask);
        const auto missing = RenderUploadRequestBuilder::Build(
            prepared, RenderResourceHandle{901u, 1u}, 8u, {});
        EXPECT_EQ(missing.code, RenderUploadRequestBuildCode::InvalidResource);
        EXPECT_FALSE(missing.request);

        ASSERT_TRUE(prepared.SetTexture("albedo", m_primary->GetAlbedoTexture()));
        ASSERT_TRUE(prepared.SetTexture("normal", m_alternate->GetAlbedoTexture()));
        EXPECT_EQ(prepared.GetMaterialDefinition().textureSlots.size(), 2u);
        EXPECT_EQ(prepared.GetMaterialSourceData().transport, original.parameters.transport);
        EXPECT_TRUE(prepared.GetMaterial()->GetNormalTexture().has_value());
    }

    TEST_F(MaterialInstanceResourceFixture, RuntimeKeyCollisionFailsClosed)
    {
        const MaterialInstanceCreateResult first = Create("shared-key");
        ASSERT_TRUE(first.receipt.Succeeded());
        const MaterialInstanceCreateResult duplicate = Create("shared-key");
        EXPECT_EQ(duplicate.receipt.code, MaterialInstanceMutationCode::RuntimeKeyConflict);
        EXPECT_FALSE(duplicate.instance.IsValid());
        EXPECT_EQ(duplicate.receipt.resourceId, first.receipt.resourceId);
    }

    TEST_F(MaterialInstanceResourceFixture,
           IndependentlyPublishedParentClosureSurvivesInstanceUnload)
    {
        const MaterialInstanceCreateResult created = Create("owned-instance");
        ASSERT_TRUE(created.receipt.Succeeded());
        ASSERT_TRUE(created.instance.IsValid());

        const ResourceId instanceId = created.instance.GetId();
        const ResourceId parentId = m_primary.GetId();
        const ResourceId textureId = m_primary->GetAlbedoTexture().GetId();
        const AssetKey parentKey = MakeAssetKey("primary.mat", ResourceType::Material);
        ASSERT_TRUE(m_manager.GetCache().Contains(instanceId));
        ASSERT_TRUE(m_manager.GetCache().Contains(parentId));
        ASSERT_TRUE(m_manager.GetCache().Contains(textureId));

        std::vector<ResourceId> beforeUnload;
        m_manager.SetLifecycleEventCallback(
            [&beforeUnload](const ResourceLifecycleEvent& event)
            {
                if (event.type == ResourceLifecycleEventType::BeforeUnload)
                {
                    beforeUnload.push_back(event.resourceId);
                }
            });

        EXPECT_EQ(m_manager.Unload(created.assetKey),
                  AssetResidencyReleaseResult::Unloaded);
        m_manager.ProcessCompletedLoads();

        EXPECT_FALSE(m_manager.GetCache().Contains(instanceId));
        EXPECT_TRUE(m_manager.GetCache().Contains(parentId));
        EXPECT_TRUE(m_manager.GetCache().Contains(textureId));
        EXPECT_NE(m_manager.GetRegistry()->FindById(parentId), std::nullopt);
        EXPECT_NE(m_manager.GetRegistry()->FindById(textureId), std::nullopt);
        ASSERT_EQ(beforeUnload.size(), 1u);
        EXPECT_EQ(beforeUnload.front(), instanceId);

        EXPECT_EQ(m_manager.Unload(parentKey),
                  AssetResidencyReleaseResult::Unloaded);
        m_manager.ProcessCompletedLoads();

        EXPECT_FALSE(m_manager.GetCache().Contains(parentId));
        EXPECT_FALSE(m_manager.GetCache().Contains(textureId));
        ASSERT_EQ(beforeUnload.size(), 3u);
        EXPECT_EQ(beforeUnload[1], parentId);
        EXPECT_EQ(beforeUnload[2], textureId);
        m_manager.SetLifecycleEventCallback({});
    }

    TEST_F(MaterialInstanceResourceFixture,
           ReleasingParentClaimBeforeInstanceDoesNotLeaveStickyClosureOwnership)
    {
        const MaterialInstanceCreateResult created = Create("release-parent-first");
        ASSERT_TRUE(created.receipt.Succeeded());
        ASSERT_TRUE(created.instance.IsValid());

        const ResourceId instanceId = created.instance.GetId();
        const ResourceId parentId = m_primary.GetId();
        const ResourceId textureId = m_primary->GetAlbedoTexture().GetId();
        const AssetKey parentKey = MakeAssetKey("primary.mat", ResourceType::Material);

        // The active root claim is consumed even though the live instance is
        // still a graph consumer. Its physical cache record must remain, but
        // it must no longer retain itself when the final consumer releases.
        EXPECT_EQ(m_manager.Unload(parentKey),
                  AssetResidencyReleaseResult::Unloaded);
        EXPECT_FALSE(m_manager.IsLoaded(parentKey));
        EXPECT_TRUE(m_manager.GetCache().Contains(parentId));
        EXPECT_TRUE(m_manager.GetCache().Contains(textureId));
        EXPECT_TRUE(m_manager.GetCache().Contains(instanceId));

        EXPECT_EQ(m_manager.Unload(created.assetKey),
                  AssetResidencyReleaseResult::Unloaded);
        m_manager.ProcessCompletedLoads();

        EXPECT_FALSE(m_manager.GetCache().Contains(instanceId));
        EXPECT_FALSE(m_manager.GetCache().Contains(parentId));
        EXPECT_FALSE(m_manager.GetCache().Contains(textureId));
        EXPECT_EQ(m_manager.GetRegistry()->FindById(instanceId), std::nullopt);
        EXPECT_EQ(m_manager.GetRegistry()->FindById(parentId), std::nullopt);
        EXPECT_EQ(m_manager.GetRegistry()->FindById(textureId), std::nullopt);
        EXPECT_FALSE(m_manager.FindPublishedAssetKey(parentId).has_value());
    }

    TEST_F(MaterialInstanceResourceFixture,
           ConcurrentCacheHitsReactivateOnePendingParentOwnershipRecord)
    {
        const MaterialInstanceCreateResult created = Create("concurrent-reactivate");
        ASSERT_TRUE(created.receipt.Succeeded());

        const ResourceId parentId = m_primary.GetId();
        const ResourceId textureId = m_primary->GetAlbedoTexture().GetId();
        const AssetKey parentKey = MakeAssetKey("primary.mat", ResourceType::Material);
        EXPECT_EQ(m_manager.Unload(parentKey),
                  AssetResidencyReleaseResult::Unloaded);
        EXPECT_FALSE(m_manager.IsLoaded(parentKey));
        EXPECT_TRUE(m_manager.GetCache().Contains(parentId));

        MaterialHandle firstCacheHit;
        MaterialHandle secondCacheHit;
        std::thread first([&]
        {
            firstCacheHit = m_manager.Load<MaterialResource>("primary.mat");
        });
        std::thread second([&]
        {
            secondCacheHit = m_manager.Load<MaterialResource>("primary.mat");
        });
        first.join();
        second.join();

        ASSERT_TRUE(firstCacheHit.IsValid());
        ASSERT_TRUE(secondCacheHit.IsValid());
        EXPECT_EQ(firstCacheHit.Get(), m_primary.Get());
        EXPECT_EQ(secondCacheHit.Get(), m_primary.Get());
        EXPECT_TRUE(m_manager.IsLoaded(parentKey));

        // The reactivated claim retains the independently published parent
        // when the instance leaves. A later explicit parent release removes
        // the remaining material and texture closure.
        EXPECT_EQ(m_manager.Unload(created.assetKey),
                  AssetResidencyReleaseResult::Unloaded);
        EXPECT_TRUE(m_manager.GetCache().Contains(parentId));
        EXPECT_TRUE(m_manager.GetCache().Contains(textureId));
        EXPECT_EQ(m_manager.Unload(parentKey),
                  AssetResidencyReleaseResult::Unloaded);
        EXPECT_FALSE(m_manager.GetCache().Contains(parentId));
        EXPECT_FALSE(m_manager.GetCache().Contains(textureId));
    }

    TEST_F(MaterialInstanceResourceFixture, InstanceUpdatesRequireOwnerThread)
    {
        const MaterialInstanceCreateResult created = Create();
        ASSERT_TRUE(created.receipt.Succeeded());

        MaterialInstancePatch patch;
        patch.roughnessFactor = 0.25f;
        MaterialInstanceMutationReceipt receipt;
        std::thread worker([&]
        {
            receipt = m_manager.UpdateMaterialInstance(created.instance, patch);
        });
        worker.join();
        EXPECT_EQ(receipt.code, MaterialInstanceMutationCode::OwnerThreadRequired);
        EXPECT_EQ(created.instance->GetRevision(), 1u);
    }

    TEST_F(MaterialInstanceResourceFixture, DependencyChangesRejectWhileLeaseIsLive)
    {
        const MaterialInstanceCreateResult created = Create();
        ASSERT_TRUE(created.receipt.Succeeded());
        AssetResidencyLease lease =
            m_manager.AcquireAssetResidencyLease(created.assetKey);
        ASSERT_TRUE(lease.IsValid());

        MaterialInstancePatch patch;
        patch.textureOverrides.emplace("albedo", m_alternate->GetAlbedoTexture());
        MaterialInstanceMutationReceipt receipt =
            m_manager.UpdateMaterialInstance(created.instance, patch);
        EXPECT_EQ(receipt.code, MaterialInstanceMutationCode::NeedsResidencyRefresh);
        EXPECT_EQ(created.instance->GetAlbedoTexture().Get(),
                  m_primary->GetAlbedoTexture().Get());

        lease.Reset();
        receipt = m_manager.UpdateMaterialInstance(created.instance, patch);
        EXPECT_EQ(receipt.code, MaterialInstanceMutationCode::Applied);
        EXPECT_EQ(created.instance->GetAlbedoTexture().Get(),
                  m_alternate->GetAlbedoTexture().Get());

        AssetResidencyLease newLease = m_manager.AcquireAssetResidencyLease(created.assetKey);
        ASSERT_TRUE(newLease.IsValid());
        EXPECT_EQ(m_manager.Unload(m_alternate->GetAlbedoTexture().GetId()),
                  AssetResidencyReleaseResult::BlockedByLease);
    }

    TEST_F(MaterialInstanceResourceFixture,
           TextureOverridesRequireCanonicalPublishedIdentity)
    {
        const MaterialInstanceCreateResult created = Create();
        ASSERT_TRUE(created.receipt.Succeeded());
        const TextureHandle canonical = m_alternate->GetAlbedoTexture();
        ASSERT_TRUE(canonical.IsValid());

        auto* forgedRaw = new ForgedTextureResource();
        TextureMetadata metadata;
        metadata.width = 1;
        metadata.height = 1;
        metadata.format = TextureFormat::RGBA8;
        forgedRaw->SetData({0, 0, 0, 255}, metadata);
        forgedRaw->SetId(canonical.GetId());
        forgedRaw->ForceLoadedForValidation();
        TextureHandle forged(forgedRaw);

        MaterialInstancePatch patch;
        patch.textureOverrides.emplace("albedo", forged);
        const MaterialInstanceMutationReceipt receipt =
            m_manager.UpdateMaterialInstance(created.instance, patch);
        EXPECT_EQ(receipt.code,
                  MaterialInstanceMutationCode::DependencyUnavailable);
        EXPECT_NE(created.instance->GetAlbedoTexture().Get(), forged.Get());
    }

    TEST_F(MaterialInstanceResourceFixture,
           EvictionFullyUnloadsRuntimeIdentityAndAllowsKeyReuse)
    {
        const MaterialInstanceCreateResult created = Create("evictable");
        ASSERT_TRUE(created.receipt.Succeeded());
        ASSERT_EQ(m_manager.Evict(created.assetKey),
                  AssetResidencyReleaseResult::Unloaded);
        EXPECT_FALSE(m_manager.IsLoaded(created.assetKey));

        const MaterialInstanceCreateResult recreated = Create("evictable");
        EXPECT_TRUE(recreated.receipt.Succeeded());
        EXPECT_EQ(recreated.receipt.resourceId, created.receipt.resourceId);
        EXPECT_NE(recreated.instance.Get(), created.instance.Get());
    }

    TEST_F(MaterialInstanceResourceFixture, LifecycleEventsAreReadyReloadedBeforeUnload)
    {
        std::vector<ResourceLifecycleEventType> events;
        m_manager.SetLifecycleEventCallback(
            [&events](const ResourceLifecycleEvent& event)
            {
                events.push_back(event.type);
            });

        const MaterialInstanceCreateResult created = Create();
        ASSERT_TRUE(created.receipt.Succeeded());
        m_manager.ProcessCompletedLoads();
        ASSERT_EQ(events.size(), 1u);
        EXPECT_EQ(events.front(), ResourceLifecycleEventType::Ready);

        MaterialInstancePatch patch;
        patch.occlusionStrength = 0.6f;
        EXPECT_EQ(m_manager.UpdateMaterialInstance(created.instance, patch).code,
                  MaterialInstanceMutationCode::Applied);
        m_manager.ProcessCompletedLoads();
        ASSERT_EQ(events.size(), 2u);
        EXPECT_EQ(events.back(), ResourceLifecycleEventType::Reloaded);

        EXPECT_EQ(m_manager.Unload(created.assetKey), AssetResidencyReleaseResult::Unloaded);
        m_manager.ProcessCompletedLoads();
        ASSERT_EQ(events.size(), 3u);
        EXPECT_EQ(events.back(), ResourceLifecycleEventType::BeforeUnload);

        // The callback captures test-local storage. Detach it before the test
        // body destroys that storage and the fixture subsequently shuts down
        // the manager, which may drain additional lifecycle notifications.
        m_manager.SetLifecycleEventCallback({});
    }
} // namespace
