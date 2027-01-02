#include "Renderer/SceneDrawPreparation.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Graph/RenderSetupRecorder.h"
#include "Render/Material/MaterialClassification.h"
#include "Render/Material/MaterialSystem.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Renderer/RenderScene.h"
#include "Render/Renderer/ViewData.h"
#include "Resources/RenderResourceRegistry.h"
#include "Resources/RenderResourceResolver.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <future>
#include <numeric>
#include <tuple>
#include <utility>

namespace RVX
{
namespace
{
    MeshPassResourceAvailability ResolvePassResourceAvailability(
        const RenderResourceRegistry* registry,
        RenderResourceHandle handle,
        bool gpuDataReady)
    {
        if (registry == nullptr || !handle.IsValid())
        {
            return MeshPassResourceAvailability::Unavailable;
        }

        const RenderResourceStatus status = registry->QueryStatus(handle);
        if (status.code != RenderResourceStatusCode::Current)
        {
            return MeshPassResourceAvailability::Unavailable;
        }

        switch (status.state)
        {
            case RenderResourcePublicState::Reserved:
            case RenderResourcePublicState::UploadQueued:
            case RenderResourcePublicState::Uploading:
                return MeshPassResourceAvailability::Pending;
            case RenderResourcePublicState::GPUReady:
            case RenderResourcePublicState::ReplacementQueued:
            case RenderResourcePublicState::Replacing:
                return gpuDataReady
                           ? MeshPassResourceAvailability::Ready
                           : MeshPassResourceAvailability::Unavailable;
            case RenderResourcePublicState::Released:
            case RenderResourcePublicState::Failed:
            case RenderResourcePublicState::Evicting:
            default:
                return MeshPassResourceAvailability::Unavailable;
        }
    }

    RenderDrawFlags SetRenderDrawFlag(RenderDrawFlags flags,
                                      RenderDrawFlags flag,
                                      bool enabled)
    {
        const uint32 flagBits = static_cast<uint32>(flag);
        const uint32 resultBits = enabled
                                      ? static_cast<uint32>(flags) | flagBits
                                      : static_cast<uint32>(flags) & ~flagBits;
        return static_cast<RenderDrawFlags>(resultBits);
    }

    [[nodiscard]] bool HasMirroredWinding(const Mat4& worldMatrix) noexcept
    {
        const float32 determinant = glm::determinant(Mat3(worldMatrix));
        return std::isfinite(determinant) && determinant < 0.0f;
    }

    void ResolveDrawPacketPreparationBindings(RenderDrawPacket& packet, const RenderResourceRegistry* registry,
                                              const MaterialSystem* materialSystem)
    {
        const MeshGPUBuffers buffers = ResolveRenderMeshBuffers(
            registry, packet.geometryKey.mesh);
        if (buffers.IsValid() &&
            packet.geometryKey.submeshIndex < buffers.submeshes.size())
        {
            const SubmeshGPUInfo& submesh =
                buffers.submeshes[packet.geometryKey.submeshIndex];
            packet.arguments.indexCount = submesh.indexCount;
            packet.arguments.firstIndex = submesh.indexOffset;
            packet.arguments.vertexOffset = submesh.baseVertex;
        }
        packet.materialInstanceKey = materialSystem
            ? materialSystem->ResolveInstanceBindingKey(
                  packet.materialKey.material)
            : MaterialInstanceBindingKey{};
        packet.pipelineKey.materialTransport = false;
        if (packet.materialKey.material.IsValid())
        {
            packet.pipelineKey.materialPolicyValid = materialSystem != nullptr &&
                materialSystem->ResolveSurfacePipelinePolicy(
                    packet.materialKey.material,
                    packet.pipelineKey.cullMode,
                    packet.pipelineKey.shadowPolicy,
                    packet.pipelineKey.requiresUV1,
                    packet.pipelineKey.surfacePathEligibility,
                    packet.pipelineKey.blendMode,
                    packet.pipelineKey.shadingModel,
                    packet.translucencySortPriority,
                    &packet.pipelineKey.materialTransport);
            if (packet.pipelineKey.materialPolicyValid && packet.pipelineKey.materialTransport)
            {
                const auto* material = registry ? registry->ResolveMaterial(packet.materialKey.material) : nullptr;
                if (!material || !material->metadataValid)
                {
                    packet.pipelineKey.materialPolicyValid = false;
                }
                else
                {
                    const auto flags = material->sourceData.transport.flags;
                    constexpr uint32 directional = RVX_MATERIAL_TRANSPORT_ANISOTROPY |
                                                   RVX_MATERIAL_TRANSPORT_FIBER;
                    if ((flags & directional) && !buffers.HasNormalMapTangentBasis())
                    {
                        RVX_CORE_ERROR("Material {} requires a valid authored tangent frame",
                                       packet.materialKey.material.slot);
                        packet.pipelineKey.materialPolicyValid = false;
                    }
                    if (flags & RVX_MATERIAL_TRANSPORT_SOLID)
                    {
                        const auto* mesh = registry->ResolveMesh(packet.geometryKey.mesh);
                        if (!mesh || packet.pipelineKey.skinned ||
                            packet.geometryKey.indexType != MeshUploadIndexType::UInt32 ||
                            mesh->createInfo.indexType != MeshUploadIndexType::UInt32 ||
                            !mesh->FindSolidBox(packet.geometryKey.submeshIndex))
                        {
                            RVX_CORE_ERROR("Solid material {} requires a verified rigid closed box "
                                           "with matching 32-bit triangle indices",
                                           packet.materialKey.material.slot);
                            packet.pipelineKey.materialPolicyValid = false;
                        }
                    }
                }
            }
            packet.flags = ApplyMaterialShadowPolicy(
                packet.flags,
                packet.pipelineKey.materialPolicyValid,
                packet.pipelineKey.shadowPolicy);
            // Preserve object handedness even for no-cull surfaces. The
            // material shader consumes SV_IsFrontFace to orient the TBN for
            // double-sided lighting, so front-face selection remains part of
            // the observable pipeline contract when raster culling is off.
        }
        else
        {
            packet.pipelineKey.cullMode = MaterialCullMode::Back;
            packet.pipelineKey.shadowPolicy =
                MaterialShadowPolicy::CastAndReceive;
            packet.pipelineKey.materialPolicyValid = true;
            packet.pipelineKey.requiresUV1 = false;
            packet.pipelineKey.blendMode = packet.materialKey.materialMode ==
                    RenderMaterialMode::Transparent
                ? MaterialBlendMode::AlphaBlend
                : MaterialBlendMode::Opaque;
            packet.pipelineKey.shadingModel =
                MaterialShadingModel::StandardLit;
            packet.translucencySortPriority = 0;
            packet.pipelineKey.surfacePathEligibility =
                packet.materialKey.materialMode == RenderMaterialMode::Transparent
                    ? SurfacePathEligibility::ForwardTranslucency
                    : SurfacePathEligibility::ForwardSpecialOpaque;
        }
        // The marks of a mesh live in the second UV set, whether its material reads that set or not.
        if (!packet.pipelineKey.skinned && buffers.HasTextureCoordinateSet(1))
        {
            const RenderMeshResourceData* mesh = registry->ResolveMesh(packet.geometryKey.mesh);
            const MeshSurfaceMarks marks =
                mesh != nullptr ? mesh->GetSurfaceMarks(packet.geometryKey.submeshIndex) : MeshSurfaceMarks{};
            if ((packet.materialKey.materialMode == RenderMaterialMode::Masked && marks.foliage) ||
                (packet.materialKey.materialMode == RenderMaterialMode::Opaque && marks.ground))
            {
                packet.pipelineKey.requiresUV1 = true;
            }
        }
    }

    [[nodiscard]] AABB PadWindBounds(const AABB& bounds, float32 padding) noexcept
    {
        if (padding <= 0.0f || !bounds.IsValid())
            return bounds;

        // The render snapshot describes one wind field. Padding all render
        // bounds conservatively avoids coupling CPU visibility to mesh data.
        const Vec3 expansion(padding, 0.0f, padding);
        return AABB(bounds.GetMin() - expansion, bounds.GetMax() + expansion);
    }

    class RenderDrawClassificationBindingResolver final
        : public IRenderDrawClassificationBindingResolver
    {
    public:
        RenderDrawClassificationBindingResolver(const RenderResourceRegistry* registry,
                                                const MaterialSystem* materialSystem) noexcept
            : m_registry(registry), m_materialSystem(materialSystem)
        {
        }

        void Resolve(RenderDrawPacket& packet) const override
        {
            ResolveDrawPacketPreparationBindings(packet, m_registry, m_materialSystem);
        }

    private:
        const RenderResourceRegistry* m_registry = nullptr;
        const MaterialSystem* m_materialSystem = nullptr;
    };

    MeshPassProcessorInput MakeMeshPassProcessorInput(RenderDrawPacket packet, const RenderResourceRegistry* registry,
                                                      const MaterialSystem* materialSystem, uint32 sourceOrdinal,
                                                      float32 viewDepth, uint32 classificationIndex)
    {
        ResolveDrawPacketPreparationBindings(packet, registry, materialSystem);
        const MeshGPUBuffers buffers = ResolveRenderMeshBuffers(
            registry, packet.geometryKey.mesh);
        const bool geometryReady = buffers.IsValid() &&
            packet.geometryKey.submeshIndex < buffers.submeshes.size();

        MeshPassProcessorInput input;
        input.packet = packet;
        if (registry != nullptr)
        {
            input.geometryAssetId =
                registry->GetExactAssetId(packet.geometryKey.mesh);
            input.materialAssetId =
                registry->GetExactAssetId(packet.materialKey.material);
            // Presence is independent of any numeric coincidence with a physical AssetId.
            input.geometryRasterOrderKey = registry->GetCookedRasterOrderKey(packet.geometryKey.mesh);
            input.materialRasterOrderKey = registry->GetCookedRasterOrderKey(packet.materialKey.material);
        }
        input.availability.pipeline = MeshPassResourceAvailability::Ready;
        input.availability.geometry = ResolvePassResourceAvailability(
            registry, packet.geometryKey.mesh, geometryReady);
        input.availability.material = ResolvePassResourceAvailability(
            registry,
            packet.materialKey.material,
            registry != nullptr &&
                registry->ResolveMaterial(packet.materialKey.material) != nullptr);
        if (packet.materialKey.materialMode == RenderMaterialMode::Masked && packet.pipelineKey.requiresUV1)
        {
            // Only the shaders of direct draws bend the plants. Depth and color must agree.
            const RenderMeshResourceData* mesh =
                registry != nullptr ? registry->ResolveMesh(packet.geometryKey.mesh) : nullptr;
            input.availability.specialMaterial =
                mesh != nullptr && mesh->GetSurfaceMarks(packet.geometryKey.submeshIndex).bends;
        }
        input.sourceOrdinal = sourceOrdinal;
        input.viewDepth = viewDepth;
        input.classificationIndex = classificationIndex;
        return input;
    }

    RenderDrawPacket BuildShadowPacket(const RenderScene& scene,
                                       const RenderObject& object,
                                       const MeshBatch& batch)
    {
        RenderDrawPacket packet;
        if (scene.FindCachedDrawPacketTemplate(batch, packet))
        {
            packet.objectId = batch.objectId;
            packet.primitiveData = batch.primitiveData;
            packet.submeshIndex = batch.submeshIndex;
        }
        else
        {
            packet = BuildLegacyMaterialDrawPacket(batch);
        }
        packet.pipelineKey.reverseWinding =
            HasMirroredWinding(object.worldMatrix);
        packet.flags = SetRenderDrawFlag(
            packet.flags,
            RenderDrawFlags::CastsShadow,
            packet.pipelineKey.materialPolicyValid && object.castsShadow &&
                MaterialShadowPolicyCasts(
                    packet.pipelineKey.shadowPolicy));
        packet.flags = ApplyMaterialShadowPolicy(
            packet.flags,
            packet.pipelineKey.materialPolicyValid,
            packet.pipelineKey.shadowPolicy);
        const bool skinned = object.HasSkinningData();
        packet.flags = SetRenderDrawFlag(
            packet.flags, RenderDrawFlags::Skinned, skinned);
        // Shadow packets specialize the pass and shadow flag after reading a
        // retained template. Keep their pipeline identity synchronized with
        // the object-level skinning contract as well.
        packet.pipelineKey.skinned = skinned;
        return packet;
    }

    MeshBatch BuildLegacyShadowBatch(const RenderObject& object,
                                     uint32 objectIndex,
                                     uint32 submeshIndex,
                                     const SubmeshGPUInfo* submesh)
    {
        RenderBatchFlags flags = RenderBatchFlags::None;
        if (object.HasSkinningData())
            flags |= RenderBatchFlags::Skinned;
        if (object.castsShadow)
            flags |= RenderBatchFlags::CastsShadow;
        if (object.receivesShadow)
            flags |= RenderBatchFlags::ReceivesShadow;

        const RenderMaterialMode materialMode =
            submeshIndex < object.materialModes.size()
                ? object.materialModes[submeshIndex]
                : RenderMaterialMode::Opaque;
        if (materialMode == RenderMaterialMode::Masked)
            flags |= RenderBatchFlags::Masked;
        if (materialMode == RenderMaterialMode::Transparent)
            flags |= RenderBatchFlags::Transparent;
        if (!object.material.IsValid())
            flags |= RenderBatchFlags::MissingMaterial;

        MeshBatch batch;
        batch.objectId = object.entityId;
        batch.mesh = object.mesh;
        batch.material = object.material;
        batch.submeshIndex = submeshIndex;
        batch.primitiveData = objectIndex;
        batch.materialMode = materialMode;
        batch.flags = flags;
        if (submesh != nullptr)
        {
            batch.geometry.indexOffset = submesh->indexOffset;
            batch.geometry.indexCount = submesh->indexCount;
            batch.geometry.baseVertex = submesh->baseVertex;
        }
        return batch;
    }

    struct RasterAssetOrder
    {
        uint64 material = 0;
        uint64 mesh = 0;

        [[nodiscard]] bool IsValid() const noexcept { return material != 0 && mesh != 0; }
    };

    [[nodiscard]] RasterAssetOrder ResolveRasterAssetOrder(
        const RenderResourceRegistry& resources, const RenderDrawItem& item) noexcept
    {
        return {resources.GetRasterOrderKey(item.material), resources.GetRasterOrderKey(item.mesh)};
    }

    using RasterProjectionOrderKey = std::tuple<uint64, uint64, uint32, RenderObjectId>;

    [[nodiscard]] RasterProjectionOrderKey MakeRasterProjectionOrderKey(
        const RenderDrawItem& item, const RasterAssetOrder& order) noexcept
    {
        return {order.material, order.mesh, item.submeshIndex, item.packet.objectId};
    }

} // namespace

void Detail::OrderAssetBackedRasterDraws(
    PreparedSceneDraws& state, const RenderResourceRegistry* resources)
{
    if (resources == nullptr ||
        (state.coarseOpaqueDrawItems.size() < 2 && state.coarseMaskedDrawItems.size() < 2))
    {
        return;
    }

    // Split Direct routes keep projection order. Cooked keys survive relocation,
    // and legacy resources keep their exact asset ordering. The original handles
    // and classification indices still identify the actual draw.
    std::vector<RasterAssetOrder> assets(state.classification.entries.size());
    const auto order = [&](std::vector<RenderDrawItem>& coarse,
                           std::vector<RenderDrawItem>& visible)
    {
        if (coarse.size() < 2)
        {
            return;
        }
        // Both projections come from the same classification. Resolve each
        // coarse entry once, before changing either list, including culled rows.
        for (const RenderDrawItem& item : coarse)
        {
            if (item.classificationIndex >= assets.size() || item.packet.objectId == 0)
            {
                return;
            }
            auto& resolved = assets[item.classificationIndex];
            resolved = ResolveRasterAssetOrder(*resources, item);
            if (!resolved.IsValid())
            {
                return;
            }
        }
        for (const RenderDrawItem& item : visible)
        {
            if (item.classificationIndex >= assets.size() ||
                !assets[item.classificationIndex].IsValid())
            {
                return;
            }
        }

        const auto keyOf = [&assets](const RenderDrawItem& item)
        {
            return MakeRasterProjectionOrderKey(item, assets[item.classificationIndex]);
        };
        const auto before = [&keyOf](const RenderDrawItem& lhs, const RenderDrawItem& rhs)
        {
            return keyOf(lhs) < keyOf(rhs);
        };
        std::sort(coarse.begin(), coarse.end(), before);
        std::sort(visible.begin(), visible.end(), before);
    };
    order(state.coarseOpaqueDrawItems, state.opaqueDrawItems);
    order(state.coarseMaskedDrawItems, state.maskedDrawItems);
}

Detail::ShadowClassificationIndex::ShadowClassificationIndex(
    const RenderSceneDrawClassification& classification)
    : m_entries(classification.entries)
    , m_objectOffsets(static_cast<size_t>(classification.stats.sceneObjectCount) + 1)
{
    const uint32 objectCount = classification.stats.sceneObjectCount;
    for (const RenderSceneDrawClassificationEntry& entry : m_entries)
    {
        const auto primitive = entry.draw.packet.primitiveData;
        if (primitive < objectCount)
        {
            ++m_objectOffsets[primitive];
        }
    }
    std::partial_sum(m_objectOffsets.begin(), m_objectOffsets.end(), m_objectOffsets.begin());
    m_entryPositions.resize(m_objectOffsets.back());

    // The prefix sums are initially the end offsets. Fill each object range
    // backwards to produce its start offset and preserve the original order.
    for (size_t position = m_entries.size(); position > 0; --position)
    {
        const auto primitive = m_entries[position - 1].draw.packet.primitiveData;
        if (primitive < objectCount)
        {
            m_entryPositions[--m_objectOffsets[primitive]] = static_cast<uint32>(position - 1);
        }
    }
}

Detail::ShadowClassificationIndex::LookupResult Detail::ShadowClassificationIndex::Find(
    const RenderDrawPacket& packet) const noexcept
{
    const auto primitive = packet.primitiveData;
    if (primitive >= m_objectOffsets.size() - 1)
    {
        return {};
    }

    const uint32 first = m_objectOffsets[primitive];
    const uint32 count = m_objectOffsets[primitive + 1] - first;
    const auto positions = std::span<const uint32>(m_entryPositions).subspan(first, count);
    const auto found = std::find_if(positions.begin(), positions.end(), [&](uint32 position)
    {
        const RenderDrawPacket& classified = m_entries[position].draw.packet;
        return classified.objectId == packet.objectId &&
               classified.primitiveData == packet.primitiveData &&
               classified.submeshIndex == packet.submeshIndex &&
               classified.geometryKey.mesh == packet.geometryKey.mesh &&
               classified.materialKey == packet.materialKey;
    });
    if (found == positions.end())
    {
        return {RVX_INVALID_INDEX, count};
    }
    return {m_entries[*found].classificationIndex,
            static_cast<uint32>(found - positions.begin()) + 1};
}

RenderPassFrameSnapshot::RenderPassFrameSnapshot(const RenderPassRecordContext& context)
{
    const auto* const source = context.meshPassPreparation;
    if (!source)
    {
        return;
    }
    // Retain only the exact immutable block used by this preparation and view.
    // Legacy or unrelated sources remain independent value snapshots.
    if (context.preparedDraws &&
        context.preparedDraws->m_meshPasses.get() == source &&
        context.view.meshPassPreparation == source)
    {
        m_meshPasses = context.preparedDraws->m_meshPasses;
    }
    else
    {
        m_meshPasses = std::make_shared<const SceneMeshPassPreparation>(*source);
    }
}

// Keep an independent classification and immutable processor output. The
// object-table owner pins the exact source and forces later writes to detach.
struct SceneDrawPreparation::FrozenSceneInputs
{
    RenderScene objects;
    RenderSceneDrawClassification classification;
    std::shared_ptr<const SceneMeshPassPreparation> packets;
    // The object table, layer mask and wind padding belong to the same
    // frozen identity. Only visibility results depend on the camera.
    std::shared_ptr<const Detail::RasterProjectionIndex> projection;
    RenderCandidateSet objectCandidates;
    RenderCandidateSet rasterCandidates;
    std::vector<uint8> coarseMask;
    std::vector<uint32> opaqueOrder;
    std::vector<uint32> maskedOrder;
    std::vector<uint32> transparentIndices;
    bool hasRasterOrder = false;

    FrozenSceneInputs(RenderScene source, const PreparedSceneDraws& state,
                      const RenderResourceRegistry& resources,
                      std::shared_ptr<const SceneMeshPassPreparation> meshPasses)
        : objects(std::move(source))
        , classification(state.classification)
        , packets(std::move(meshPasses))
        , coarseMask(state.visibility.coarseVisibleObjectMask)
    {
        projection = Detail::MakeRasterProjectionIndex(state.drawPlan);
        for (const auto& candidate : state.candidates.GetCandidates())
        {
            if (candidate.pass == RenderPassKind::Transparent)
                break;
            if (candidate.pass == RenderPassKind::None)
                (void)objectCandidates.Add(candidate);
            (void)rasterCandidates.Add(candidate);
        }
        // A subset of a strictly ordered raster list has the same order as
        // an independent sort. Missing keys and equal keys need the legacy
        // two-stage sort, whose tie order can depend on the visible set.
        const auto capture = [&](const std::vector<RenderDrawItem>& items,
                                 std::vector<uint32>& indices)
        {
            indices.reserve(items.size());
            std::optional<RasterProjectionOrderKey> previous;
            for (const auto& item : items)
            {
                if (items.size() > 1)
                {
                    const auto order = ResolveRasterAssetOrder(resources, item);
                    const auto key = MakeRasterProjectionOrderKey(item, order);
                    if (!order.IsValid() || item.packet.objectId == 0 ||
                        (previous && !(*previous < key)))
                        return false;
                    previous = key;
                }
                indices.push_back(item.classificationIndex);
            }
            return true;
        };
        hasRasterOrder = capture(state.coarseOpaqueDrawItems, opaqueOrder) &&
                         capture(state.coarseMaskedDrawItems, maskedOrder);
        for (const auto& entry : classification.entries)
            if (entry.draw.renderMode == MaterialRenderMode::Transparent &&
                entry.sceneVisible && entry.drawable &&
                entry.draw.objectIndex < coarseMask.size() && coarseMask[entry.draw.objectIndex])
                transparentIndices.push_back(entry.classificationIndex);
    }
};

SceneDrawPreparation::SceneDrawPreparation()
    : m_empty(std::make_shared<const PreparedSceneDraws>())
{
}

bool SceneDrawPreparation::IsClassificationValid(
    const RenderSceneDrawClassification& classification) const noexcept
{
    if (m_frozen && classification.structurallyValid)
    {
        // Do not compare padding or GLM object representations. The semantic
        // hash uses scalar float bits, so signed zero must remain distinct.
        const auto samePoint = [](const Vec3& a, const Vec3& b)
        {
            return std::bit_cast<uint32>(a.x) == std::bit_cast<uint32>(b.x) &&
                   std::bit_cast<uint32>(a.y) == std::bit_cast<uint32>(b.y) &&
                   std::bit_cast<uint32>(a.z) == std::bit_cast<uint32>(b.z);
        };
        const auto sameEntry = [&](const RenderSceneDrawClassificationEntry& a,
                                   const RenderSceneDrawClassificationEntry& b)
        {
            const auto& x = a.draw;
            const auto& y = b.draw;
            return a.classificationIndex == b.classificationIndex &&
                x.classificationIndex == y.classificationIndex && x.objectIndex == y.objectIndex &&
                x.submeshIndex == y.submeshIndex && x.mesh == y.mesh && x.material == y.material &&
                x.renderMode == y.renderMode && x.packet == y.packet &&
                x.translucencySortPriority == y.translucencySortPriority && x.sortKey == y.sortKey &&
                std::bit_cast<uint32>(x.viewSpaceDepth) == std::bit_cast<uint32>(y.viewSpaceDepth) &&
                a.layerMask == b.layerMask && a.sceneVisible == b.sceneVisible &&
                a.drawable == b.drawable && a.castsShadow == b.castsShadow && a.skinned == b.skinned &&
                samePoint(a.worldPosition, b.worldPosition) &&
                samePoint(a.worldBounds.GetMin(), b.worldBounds.GetMin()) &&
                samePoint(a.worldBounds.GetMax(), b.worldBounds.GetMax());
        };
        const auto& verified = m_frozen->classification;
        if (verified.structurallyValid && classification.stats == verified.stats &&
            std::equal(classification.entries.begin(), classification.entries.end(),
                       verified.entries.begin(), verified.entries.end(), sameEntry))
            return true;
    }
    return classification.IsValid();
}

std::shared_ptr<const PreparedSceneDraws> SceneDrawPreparation::GetSnapshot() const noexcept
{
    return m_current != nullptr ? m_current : m_empty;
}

std::shared_ptr<const PreparedSceneDraws> SceneDrawPreparation::Prepare(
    const SceneDrawPreparationInput& input)
{
    const auto& header = input.scene.GetAcceptedHeader();
    const auto& receipt = input.scene.GetPendingPresentedSceneReceipt();
    const auto& view = input.scene.GetView();
    const StaticKey key{&input.scene,
                        input.resources,
                        input.materials,
                        receipt.databaseInstanceId,
                        receipt.appliedSceneRevision,
                        input.resources ? input.resources->GetContentRevision() : 0,
                        header.surfaceGeneration,
                        header.temporalEpoch,
                        header.configurationRevision,
                        view.cameraCutRevision,
                        view.identity,
                        view.viewProjectionMatrix,
                        input.cameraPosition,
                        input.cameraForward,
                        view.cameraPosition,
                        view.cullingMask,
                        input.windBoundsPadding,
                        input.visibility.maxDrawDistance,
                        input.visibility.enableDistanceCulling,
                        input.occlusionRequested,
                        input.materials && input.materials->IsInitialized()};
    const auto& references = input.scene.GetReferencedResources();
    const bool validSource = input.resources && input.scene.HasAcceptedFrame() &&
        receipt.IsStructurallyValid() && receipt.completedPresentedFrameSequence == header.sequence;
    const bool eligible = validSource &&
        std::all_of(references.begin(), references.end(), [&](const RenderResourceHandle handle)
        {
            return !handle.IsValid() || input.resources->IsGPUReadyExact(handle);
        });
    bool cameraOnly = false;
    const auto rebuildReason = [&]() -> const char*
    {
        if (!validSource) return "View.Rebuild.Source";
        if (!eligible) return "View.Rebuild.ResourceReadiness";
        if (!m_previous || !m_key || !m_frozen) return "View.Rebuild.Cold";
        if (receipt.realizationMode != RenderSceneRealizationMode::StaticReuse ||
            receipt.databaseTransition != RenderSceneDatabaseTransition::None)
            return "View.Rebuild.Scene";
        if (header.explicitDiscontinuity || input.scene.IsTemporalHistoryReset() ||
            header.sequence <= 1 || input.scene.GetLastRenderedFrameSequence() != header.sequence - 1 ||
            m_previous->drawPlan.frameSequence != header.sequence - 1)
            return "View.Rebuild.History";
        // Both the frozen projection and its packets use keys from the
        // committed resource generations captured by this revision.
        if (m_key->resourceRevision != key.resourceRevision) return "View.Rebuild.ResourceRevision";
        if (&m_frozen->objects.GetObjects() != &input.scene.GetObjects())
            return "View.Rebuild.Objects";
        if (!m_previous->hasPreparedVisibility || m_previous->drawPlanBuildCode != RenderDrawPlanBuildCode::Built)
            return "View.Rebuild.Unprepared";
        StaticKey withCurrentCamera = *m_key;
        withCurrentCamera.viewProjection = key.viewProjection;
        withCurrentCamera.eye = key.eye;
        withCurrentCamera.forward = key.forward;
        withCurrentCamera.visibilityOrigin = key.visibilityOrigin;
        if (withCurrentCamera != key) return "View.Rebuild.Settings";
        if (*m_key != key)
        {
            cameraOnly = true;
            return "View.Rebuild.Camera";
        }
        return nullptr;
    }();

    std::shared_ptr<PreparedSceneDraws> next;
    if (!rebuildReason)
    {
        const ScopedRenderSetupMeasurement measure("View.ReuseStaticPreparation");
        // Preserve every old graph's immutable owner. In particular the new
        // sequence and current-frame lane selection must never leak backwards.
        next = std::make_shared<PreparedSceneDraws>(*m_previous);
        if (Detail::ReissueStaticViewDrawPlan(next->drawPlan, header.sequence))
        {
            // Pay for an independent validated copy only once reuse is proven.
            next->drawPlan.passWitness.CaptureIfAbsent(next->drawPlan.passes);
            next->visibility.diagnostics.gpuDeferredCandidateCount = 0;
            next->reusedStaticPreparation = true;
            next->reusedCameraIndependentPackets = false;
        }
        else
        {
            next.reset();
        }
    }
    auto prior = std::move(m_previous);
    m_key.reset();
    if (!next)
    {
        const ScopedRenderSetupMeasurement measure(
            rebuildReason ? rebuildReason : "View.Rebuild.InvalidPlan");
        next = std::make_shared<PreparedSceneDraws>();
        Build(input, *next, cameraOnly ? m_frozen.get() : nullptr,
              cameraOnly ? prior.get() : nullptr);
        if (!next->reusedCameraIndependentPackets ||
            next->drawPlanBuildCode != RenderDrawPlanBuildCode::Built)
        {
            m_frozen.reset();
            if (eligible && next->drawPlanBuildCode == RenderDrawPlanBuildCode::Built)
            {
                auto objects = input.scene.CaptureDrawObjects();
                // A previously exposed mutable table freezes by copying. It
                // cannot serve as a witness for subsequent in-place edits.
                if (&objects.GetObjects() == &input.scene.GetObjects())
                    m_frozen = std::make_shared<const FrozenSceneInputs>(
                        std::move(objects), *next, *input.resources, next->m_meshPasses);
            }
        }
        if (m_frozen)
            next->m_immutablePacketSource = m_frozen->packets;
    }
    if (eligible)
    {
        m_key = key;
    }
    m_current = std::move(next);
    return m_current;
}

std::shared_ptr<const PreparedSceneDraws> SceneDrawPreparation::Clear() noexcept
{
    m_key.reset();
    m_frozen.reset();
    m_previous.reset();
    m_current.reset();
    return m_empty;
}

std::shared_ptr<const PreparedSceneDraws> SceneDrawPreparation::BeginNextFrame() noexcept
{
    m_previous = std::move(m_current);
    if (!m_previous)
    {
        m_key.reset();
        m_frozen.reset();
    }
    return m_empty;
}

void SceneDrawPreparation::EnsureWritable()
{
    if (m_current == nullptr)
    {
        m_current = std::make_shared<PreparedSceneDraws>();
    }
    else if (m_current.use_count() != 1)
    {
        m_current = std::make_shared<PreparedSceneDraws>(*m_current);
    }
}

std::shared_ptr<const PreparedSceneDraws> SceneDrawPreparation::InvalidateDrawPlan()
{
    if (m_current == nullptr)
    {
        return m_empty;
    }
    EnsureWritable();
    m_current->drawPlan = {};
    m_current->m_immutablePacketSource.reset();
    m_current->drawPlanBuildCode = RenderDrawPlanBuildCode::InvalidPreparation;
    return m_current;
}

std::shared_ptr<const PreparedSceneDraws>
SceneDrawPreparation::SetDeferredVisibilityCandidateCount(uint32 count)
{
    EnsureWritable();
    m_current->visibility.diagnostics.gpuDeferredCandidateCount = count;
    return m_current;
}

void SceneDrawPreparation::Build(
    const SceneDrawPreparationInput& input, PreparedSceneDraws& state,
    const FrozenSceneInputs* frozen, const PreparedSceneDraws* prior)
{
    std::optional<ScopedRenderSetupMeasurement> scope;
    scope.emplace(frozen ? "View.ReuseClassification" : "View.Classification");
    state = {};
    state.visibility.structurallyValid = false;

    // Direct/Transparent/legacy consumers receive the CPU-final list. GPU
    // candidates deliberately start from the coarser visible+drawable list so
    // the GPU lane never inherits a CPU frustum pre-elimination.
    const RenderDrawClassificationBindingResolver bindingResolver{input.resources, input.materials};
    if (frozen)
    {
        state.classification = frozen->classification;
    }
    else if (!BuildRenderSceneDrawClassification(
            input.scene,
            RenderSceneDrawClassificationSources{&bindingResolver},
            state.classification))
    {
        state.drawPlanBuildCode =
            RenderDrawPlanBuildCode::InvalidClassification;
        return;
    }

    scope.emplace("View.Visibility");
    state.candidates.Clear();
    for (uint32 objectIndex = 0;
         !frozen && objectIndex < static_cast<uint32>(input.scene.GetObjectCount());
         ++objectIndex)
    {
        const RenderObject& object = input.scene.GetObject(objectIndex);
        RenderVisibilityCandidate candidate;
        candidate.objectIndex = objectIndex;
        // Scene visibility is view-independent. The view culling mask is
        // applied only while projecting the frozen classification below.
        candidate.objectVisible = object.visible;
        candidate.drawable = object.drawable;
        candidate.layerMask = object.layerMask;
        candidate.worldBounds = PadWindBounds(object.bounds, input.windBoundsPadding);
        (void)state.candidates.Add(candidate);
    }

    const RenderVisibilityRequest& initialVisibilityConfig = input.visibility;
    RenderVisibilityRequest visibilityRequest;
    visibilityRequest.viewProjection =
        input.scene.GetView().viewProjectionMatrix;
    visibilityRequest.cameraPosition =
        input.scene.GetView().cameraPosition;
    visibilityRequest.enableDistanceCulling =
        initialVisibilityConfig.enableDistanceCulling;
    visibilityRequest.maxDrawDistance =
        initialVisibilityConfig.maxDrawDistance;
    visibilityRequest.cullingMask = input.scene.GetView().cullingMask;
    GPUVisibilityProvider visibilityProvider;
    visibilityProvider.Evaluate(frozen ? frozen->objectCandidates : state.candidates,
                                visibilityRequest,
                                state.visibility);
    state.visibleObjectIndices = state.visibility.cpuVisibleObjectIndices;
    state.coarseCandidateObjectIndices =
        state.visibility.coarseVisibleObjectIndices;
    const uint32 viewCullingMask = input.scene.GetView().cullingMask;
    const auto removeViewLayerMismatch = [&input, viewCullingMask](uint32 index)
    {
        return index >= input.scene.GetObjectCount() ||
               !IsRenderLayerVisible(
                   input.scene.GetObject(index).layerMask,
                   viewCullingMask);
    };
    std::erase_if(state.visibleObjectIndices, removeViewLayerMismatch);
    std::erase_if(state.coarseCandidateObjectIndices, removeViewLayerMismatch);

    scope.emplace("View.Projection");
    // Evaluate emits CPU visibility only for objects in the coarse mask.
    // The frozen indices therefore cover every possible current CPU draw.
    if (frozen && frozen->hasRasterOrder &&
        frozen->coarseMask == state.visibility.coarseVisibleObjectMask &&
        Detail::ProjectFrozenDraws(state, input.cameraPosition, input.cameraForward,
                                   frozen->opaqueOrder, frozen->maskedOrder,
                                   frozen->transparentIndices))
    {
        scope.reset();
        PrepareMeshPassPackets(input, state, frozen, prior);
        return;
    }
    const bool finalProjectionBuilt = ProjectRenderSceneDrawClassification(
        state.classification,
        state.visibility.cpuVisibleObjectMask,
        viewCullingMask,
        input.cameraPosition,
        input.cameraForward,
        state.opaqueDrawItems,
        state.maskedDrawItems,
        state.transparentDrawItems,
        &state.transparentDrawListDiagnostics);

    std::vector<RenderDrawItem> ignoredTransparentCandidates;
    const bool coarseProjectionBuilt = ProjectRenderSceneDrawClassification(
        state.classification,
        state.visibility.coarseVisibleObjectMask,
        viewCullingMask,
        input.cameraPosition,
        input.cameraForward,
        state.coarseOpaqueDrawItems,
        state.coarseMaskedDrawItems,
        ignoredTransparentCandidates);

    if (!finalProjectionBuilt || !coarseProjectionBuilt)
    {
        state = {};
        state.visibility.structurallyValid = false;
        state.drawPlanBuildCode =
            RenderDrawPlanBuildCode::InvalidClassification;
        return;
    }

    Detail::OrderAssetBackedRasterDraws(state, input.resources);
    scope.reset();
    if (frozen)
        PrepareMeshPassPackets(input, state, frozen);
    else
        PrepareMeshPassPackets(input, state);

}

namespace
{
    // The coarse projection can change with view distance or ordering.
    // Only the exact ordered classification indices identify the same inputs.
    bool MatchesCoarseProjection(const PreparedSceneDraws& state,
                                 const SceneMeshPassPreparation& frozen)
    {
        const size_t count = state.coarseOpaqueDrawItems.size() + state.coarseMaskedDrawItems.size();
        if (frozen.depth.packets.size() != count || frozen.opaque.packets.size() != count)
            return false;
        size_t index = 0;
        const auto matches = [&](const RenderDrawItem& item)
        {
            const auto& depth = frozen.depth.packets[index];
            const auto& opaque = frozen.opaque.packets[index];
            ++index;
            return depth.classificationIndex == item.classificationIndex &&
                   opaque.classificationIndex == item.classificationIndex;
        };
        return std::all_of(state.coarseOpaqueDrawItems.begin(), state.coarseOpaqueDrawItems.end(), matches) &&
               std::all_of(state.coarseMaskedDrawItems.begin(), state.coarseMaskedDrawItems.end(), matches);
    }

    void RefreshViewDepths(const PreparedSceneDraws& state, MeshPassPacketStream& stream)
    {
        size_t index = 0;
        for (const auto& item : state.coarseOpaqueDrawItems)
            stream.packets[index++].viewDepth = item.viewSpaceDepth;
        for (const auto& item : state.coarseMaskedDrawItems)
            stream.packets[index++].viewDepth = item.viewSpaceDepth;
        // Group ordering depends on the packet and ordinal, never on view
        // depth. GPU candidates are separate value copies of the source rows.
        for (size_t i = 0; i < stream.sortedGPUCandidates.size(); ++i)
        {
            const auto source = stream.sortedGPUCandidatePacketIndices[i];
            stream.sortedGPUCandidates[i].viewDepth = stream.packets[source].viewDepth;
        }
    }
}

void SceneDrawPreparation::PrepareMeshPassPackets(
    const SceneDrawPreparationInput& input, PreparedSceneDraws& state,
    const FrozenSceneInputs* frozenInputs, const PreparedSceneDraws* prior)
{
    const auto* frozen = frozenInputs ? frozenInputs->packets.get() : nullptr;
    std::optional<ScopedRenderSetupMeasurement> scope;
    scope.emplace("View.MeshPassPackets");
    SceneMeshPassPreparation meshPasses;

    DepthMeshPassProcessor depthProcessor;
    OpaqueMeshPassProcessor opaqueProcessor;
    TransparentMeshPassProcessor transparentProcessor;
    ShadowMeshPassProcessor shadowProcessor;

    uint32 materialSourceOrdinal = 0;
    const auto prepareMaterialItems =
        [&meshPasses, &input, &depthProcessor, &opaqueProcessor, &materialSourceOrdinal](
            const std::vector<RenderDrawItem>& drawItems)
    {
        for (const RenderDrawItem& item : drawItems)
        {
            MeshPassProcessorInput packetInput =
                MakeMeshPassProcessorInput(item.packet, input.resources, input.materials, materialSourceOrdinal++,
                                           item.viewSpaceDepth, item.classificationIndex);
            meshPasses.depth.Record(depthProcessor.Process(packetInput));
            meshPasses.opaque.Record(opaqueProcessor.Process(packetInput));
        }
    };
    // Distance order is only needed by the public index lists. Projection
    // and packet preparation use masks and the independently ordered items.
    const auto sortIndices = [&scene = input.scene, eye = input.scene.GetView().cameraPosition,
                              &visible = state.visibleObjectIndices,
                              &coarse = state.coarseCandidateObjectIndices]
    {
        const bool identicalLists = visible == coarse;
        scene.SortVisibleObjects(visible, eye);
        if (identicalLists)
            coarse = visible;
        else
            scene.SortVisibleObjects(coarse, eye);
    };
    const bool reuse = frozen && MatchesCoarseProjection(state, *frozen);
    // Declared after meshPasses so unwinding joins before storage is released.
    // The worker exclusively writes depth, shadow and the public index lists.
    std::future<void> sorting;
    if (prior && reuse && state.coarseCandidateObjectIndices.size() >= 1024)
    {
        scope.emplace("View.StartSort");
        sorting = std::async(std::launch::async | std::launch::deferred,
            [sortIndices, frozen, &state, &meshPasses]
            {
                sortIndices();
                meshPasses.depth = frozen->depth;
                RefreshViewDepths(state, meshPasses.depth);
                meshPasses.shadow = frozen->shadow;
            });
    }
    else
    {
        scope.emplace("View.Sort");
        sortIndices();
    }
    if (reuse)
    {
        scope.emplace("View.ReuseMaterialGroups");
        if (!sorting.valid())
        {
            meshPasses.depth = frozen->depth;
            RefreshViewDepths(state, meshPasses.depth);
        }
        meshPasses.opaque = frozen->opaque;
        RefreshViewDepths(state, meshPasses.opaque);
        state.reusedCameraIndependentPackets = true;
        scope.emplace("View.TransparentPackets");
    }
    else
    {
        scope.emplace("View.ProcessMaterialPackets");
        prepareMaterialItems(state.coarseOpaqueDrawItems);
        prepareMaterialItems(state.coarseMaskedDrawItems);
    }

    for (uint32 sourceOrdinal = 0;
         sourceOrdinal < static_cast<uint32>(state.transparentDrawItems.size());
         ++sourceOrdinal)
    {
        const RenderDrawItem& item = state.transparentDrawItems[sourceOrdinal];
        const MeshPassProcessorInput packetInput =
            MakeMeshPassProcessorInput(item.packet, input.resources, input.materials, sourceOrdinal,
                                       item.viewSpaceDepth, item.classificationIndex);
        meshPasses.transparent.Record(
            transparentProcessor.Process(packetInput));
    }

    if (frozen && !sorting.valid())
    {
        scope.emplace("View.ReuseShadowPackets");
        meshPasses.shadow = frozen->shadow;
    }
    else if (!frozen)
    {
        scope.emplace("View.ShadowPackets");
        uint32 shadowSourceOrdinal = 0;
        const Detail::ShadowClassificationIndex shadowClassification(state.classification);
        for (uint32 objectIndex = 0;
             objectIndex < static_cast<uint32>(input.scene.GetObjectCount());
             ++objectIndex)
        {
            const RenderObject& object = input.scene.GetObject(objectIndex);
            if (object.meshBatchesAuthoritative)
            {
                for (const MeshBatch& batch : object.meshBatches)
                {
                    const RenderDrawPacket packet = BuildShadowPacket(
                        input.scene, object, batch);
                    const MeshPassProcessorInput packetInput =
                        MakeMeshPassProcessorInput(packet, input.resources, input.materials, shadowSourceOrdinal++,
                                                   0.0f, shadowClassification.Find(packet).classificationIndex);
                    meshPasses.shadow.Record(
                        shadowProcessor.Process(packetInput));
                }
                continue;
            }

            // A non-resident legacy object has exactly the same conservative
            // submesh-zero classification as the main surface path. Never invent
            // shadow-only draws outside the frozen classification.
            const MeshBatch batch = BuildLegacyShadowBatch(
                object, objectIndex, 0, nullptr);
            const RenderDrawPacket packet = BuildShadowPacket(
                input.scene, object, batch);
            const MeshPassProcessorInput packetInput =
                MakeMeshPassProcessorInput(packet, input.resources, input.materials, shadowSourceOrdinal++, 0.0f,
                                           shadowClassification.Find(packet).classificationIndex);
            meshPasses.shadow.Record(shadowProcessor.Process(packetInput));
        }
    }

    scope.emplace("View.PacketGroups");
    if (!state.reusedCameraIndependentPackets)
    {
        meshPasses.depth.FinalizeGroups();
        meshPasses.opaque.FinalizeGroups();
    }
    meshPasses.transparent.FinalizeGroups();
    if (!frozen)
        meshPasses.shadow.FinalizeGroups();

    scope.emplace("View.VisibilityCandidates");
    const uint32 firstPassVisibilityCandidate = static_cast<uint32>(
        (frozenInputs ? frozenInputs->objectCandidates : state.candidates).GetCandidates().size());
    if (frozenInputs)
        state.candidates = state.reusedCameraIndependentPackets
            ? frozenInputs->rasterCandidates : frozenInputs->objectCandidates;
    const auto appendVisibilityCandidates = [&state, &input](
                                                RenderPassKind pass,
                                                const MeshPassPacketStream& stream)
    {
        for (uint32 sourcePacketIndex = 0;
             sourcePacketIndex < static_cast<uint32>(stream.packets.size());
             ++sourcePacketIndex)
        {
            const MeshPassProcessorResult& source =
                stream.packets[sourcePacketIndex];
            const RenderDrawPacket& packet = source.packet;
            if (packet.primitiveData == RVX_INVALID_PRIMITIVE_DATA_INDEX ||
                packet.primitiveData >= input.scene.GetObjectCount())
            {
                continue;
            }
            const RenderObject& object =
                input.scene.GetObject(packet.primitiveData);
            if (packet.objectId == 0 || object.entityId != packet.objectId ||
                object.mesh != packet.geometryKey.mesh)
            {
                continue;
            }
            RenderVisibilityCandidate candidate;
            candidate.sourcePacketIndex = sourcePacketIndex;
            candidate.sourceOrdinal = source.sourceOrdinal;
            candidate.objectIndex = packet.primitiveData;
            candidate.pass = pass;
            candidate.objectVisible = object.visible && IsRenderLayerVisible(
                object.layerMask, input.scene.GetView().cullingMask);
            candidate.drawable = object.drawable;
            candidate.layerMask = object.layerMask;
            candidate.worldBounds = PadWindBounds(object.bounds, input.windBoundsPadding);
            (void)state.candidates.Add(candidate);
        }
    };
    if (!state.reusedCameraIndependentPackets)
    {
        appendVisibilityCandidates(RenderPassKind::Depth, meshPasses.depth);
        appendVisibilityCandidates(RenderPassKind::Opaque, meshPasses.opaque);
    }
    appendVisibilityCandidates(RenderPassKind::Transparent,
                               meshPasses.transparent);
    // Shadow/light views are intentionally not governed by camera visibility.
    GPUVisibilityProvider visibilityProvider;
    visibilityProvider.AppendPassCandidates(state.candidates,
                                            firstPassVisibilityCandidate,
                                            state.visibility);
    state.visibility.diagnostics.occlusionRequested = input.occlusionRequested;
    state.visibility.diagnostics.occlusionAvailable = false;
    state.hasPreparedVisibility = true;

    // Reused raster candidates are already frozen. Only the transparent
    // stream was needed above; join before any consumer reads depth/shadow.
    if (sorting.valid())
    {
        scope.emplace("View.JoinSort");
        sorting.get();
    }

    const auto validateStream = [](const MeshPassPacketStream& stream)
    {
        (void)stream;
        RVX_DEBUG_ASSERT(stream.stats.HasCompleteRelevantOutcome());
        RVX_DEBUG_ASSERT(
            stream.stats.HasExactlyOneReasonPerRejectedPacket());
    };
    validateStream(meshPasses.depth);
    validateStream(meshPasses.opaque);
    validateStream(meshPasses.transparent);
    validateStream(meshPasses.shadow);

    scope.emplace("View.DrawPlan");
    // Only initiate worker jobs for independent large geometry streams.
    // Registry access, culling and the transparent order are complete here.
    const bool parallel = meshPasses.opaque.packets.size() >= 1024 &&
        meshPasses.depth.packets.size() >= 1024 && meshPasses.shadow.packets.size() >= 1024;
    const auto sequence = input.scene.GetAcceptedHeader().sequence;
    const bool canReproject = state.reusedCameraIndependentPackets && prior &&
        frozenInputs && frozenInputs->projection &&
        prior->GetImmutablePacketSource().get() == frozen &&
        prior->drawPlan.passWitness.m_passes &&
        prior->visibility.evaluatedCullingMask == state.visibility.evaluatedCullingMask &&
        prior->visibility.coarseVisibleObjectMask == state.visibility.coarseVisibleObjectMask;
    auto drawPlan = canReproject
        ? BuildCameraDrawPlan(sequence, state.classification, meshPasses,
                              state.visibility, parallel, *prior->drawPlan.passWitness.m_passes,
                              *frozenInputs->projection)
        : Detail::BuildRecordingDrawPlan(sequence, 0, state.classification,
                                         meshPasses, state.visibility, parallel);
    state.drawPlanBuildCode = drawPlan.code;
    state.drawPlan = std::move(drawPlan.plan);
    if (state.reusedCameraIndependentPackets && state.drawPlanBuildCode == RenderDrawPlanBuildCode::Built)
    {
        // Depth and sorting changed. Freeze this newly validated view only,
        // never import the static view's integrity witness.
        state.drawPlan.passWitness.CaptureIfAbsent(state.drawPlan.passes);
    }
    state.m_meshPasses = std::make_shared<const SceneMeshPassPreparation>(
        std::move(meshPasses));

}
} // namespace RVX
