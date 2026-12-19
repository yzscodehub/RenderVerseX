#include "Scene/ECS/FrozenSceneSnapshot.h"

#include "ECS/Query.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace RVX::SceneECS
{
namespace
{
    template<typename T>
    bool OnlyNonMeshWrites(ECS::Registry& registry, uint64 before, uint64 after)
    {
        if (before == after)
            return true;
        const auto writer = registry.GetSingleFragmentWriterSince<T>(before);
        return writer.IsValid() && !registry.Has<Mesh>(writer);
    }

    [[nodiscard]] bool IsAliveForSnapshot(const EntityLifecycleState& lifecycle)
    {
        return lifecycle.phase == EntityLifecyclePhase::Alive;
    }

    template<typename T>
    void SortByEntity(std::vector<T>& values)
    {
        std::sort(values.begin(), values.end(), [](const T& lhs, const T& rhs)
        {
            return lhs.id.entity < rhs.id.entity;
        });
    }

    [[nodiscard]] uint32 ClampedMaterialSlotCount(const MaterialSlots& slots)
    {
        return std::min(slots.count, MaterialSlots::MaxSlotCount);
    }
} // namespace

FrozenSceneObjectId MakeFrozenSceneObjectId(
    ECS::SceneRuntimeId sceneRuntimeId,
    ECS::EntityHandle entity,
    FrozenSceneObjectType type,
    uint32 slot)
{
    return {
        .sceneRuntimeId = sceneRuntimeId,
        .entity = entity,
        .type = type,
        .slot = slot,
    };
}

template<typename Value, std::size_t VersionCount, typename Project>
void SceneSnapshotBuilder::BuildCategory(
    ProjectionCache<Value, VersionCount>& cache,
    const std::array<uint64, VersionCount>& versions,
    std::vector<Value>& out,
    Project&& project)
{
    const bool stable = cache.lastVersions == versions;
    if (stable && cache.stableValues.has_value())
    {
        out = *cache.stableValues;
        ++m_lastProjectionStats.reusedCategories;
        return;
    }

    cache.stableValues.reset();
    cache.lastVersions.reset();
    std::forward<Project>(project)();
    SortByEntity(out);
    // Wait for a repeated signature before keeping a second copy. This
    // avoids duplicating projection work and memory for moving content.
    if (stable)
    {
        cache.stableValues.emplace(out);
    }
    cache.lastVersions = versions;
    ++m_lastProjectionStats.rebuiltCategories;
}

FrozenSceneSnapshot SceneSnapshotBuilder::Build(ECS::Registry& registry)
{
    m_lastProjectionStats = {};
    FrozenSceneSnapshot snapshot;
    snapshot.sceneRuntimeId = registry.GetSceneRuntimeId();
    snapshot.revision = ++m_lastRevision;
    snapshot.structuralJournalSequence =
        registry.GetStructuralJournal().GetNextSequence() - 1u;
    snapshot.renderWorldTransformWriteVersion =
        registry.GetFragmentWriteVersion<RenderWorldTransform>();
    const uint64 registryId = snapshot.sceneRuntimeId.GetValue();
    const uint64 structure = snapshot.structuralJournalSequence;
    const uint64 lifecycle = registry.GetFragmentWriteVersion<EntityLifecycleState>();
    const uint64 renderTransform = snapshot.renderWorldTransformWriteVersion;
    const uint64 visibility = registry.GetFragmentWriteVersion<Visibility>();

    BuildCategory(m_cameras,
                  std::array{registryId, structure, lifecycle, renderTransform,
                    registry.GetFragmentWriteVersion<Camera>()},
                  snapshot.cameras, [&]
    {
        registry.Query<ECS::Read<Camera>,
                       ECS::Read<RenderWorldTransform>,
                       ECS::Read<EntityLifecycleState>>()
            .Each([&snapshot](ECS::EntityHandle entity,
                              const Camera& camera,
                              const RenderWorldTransform& transform,
                              const EntityLifecycleState& lifecycle)
            {
                if (!camera.enabled || !IsAliveForSnapshot(lifecycle))
                {
                    return;
                }

                snapshot.cameras.push_back({
                    .id = MakeFrozenSceneObjectId(
                        snapshot.sceneRuntimeId, entity, FrozenSceneObjectType::Camera),
                    .source = camera,
                    .worldTransform = transform.matrix,
                    .transformSourceRevision = transform.sourceRevision,
                });
            });
    });

    const std::array meshVersions{
        registryId, structure, lifecycle, renderTransform, visibility,
        registry.GetFragmentWriteVersion<Mesh>(),
        registry.GetFragmentWriteVersion<MaterialSlots>(),
        registry.GetFragmentWriteVersion<Bounds>(),
        registry.GetFragmentWriteVersion<PreviousSimulationWorldTransform>(),
        registry.GetFragmentWriteVersion<SkinnedMeshBinding>()};
    // Both transform pools include cameras and lights. When only those pools
    // changed, prove that no mesh was written since the previous projection.
    // Include disabled entities so disabling a fragment cannot hide a removal.
    if (m_meshes.lastVersions && *m_meshes.lastVersions != meshVersions)
    {
        constexpr size_t renderIndex = 3;
        constexpr size_t previousIndex = 8;
        auto previous = *m_meshes.lastVersions;
        const uint64 lastRender = std::exchange(previous[renderIndex], renderTransform);
        const uint64 lastHistory = std::exchange(previous[previousIndex], meshVersions[previousIndex]);
        if (previous == meshVersions && lastRender <= renderTransform &&
            lastHistory <= meshVersions[previousIndex] &&
            renderTransform != std::numeric_limits<uint64>::max() &&
            meshVersions[previousIndex] != std::numeric_limits<uint64>::max())
        {
            bool unchanged = OnlyNonMeshWrites<RenderWorldTransform>(registry, lastRender, renderTransform) &&
                OnlyNonMeshWrites<PreviousSimulationWorldTransform>(
                    registry, lastHistory, meshVersions[previousIndex]);
            if (!unchanged)
            {
                unchanged = true;
                registry.Query<ECS::Read<Mesh>>().EachIncludingAllDisabled(
                    [&](ECS::EntityHandle entity, const Mesh&)
                    {
                        unchanged = unchanged &&
                            registry.GetFragmentWriteVersion<RenderWorldTransform>(entity) <= lastRender &&
                            registry.GetFragmentWriteVersion<PreviousSimulationWorldTransform>(entity) <= lastHistory;
                    });
            }
            if (unchanged)
                m_meshes.lastVersions = meshVersions;
        }
    }
    BuildCategory(m_meshes, meshVersions, snapshot.meshes, [&]
    {
        registry.Query<ECS::Read<Mesh>,
                       ECS::Read<MaterialSlots>,
                       ECS::Read<Visibility>,
                       ECS::Read<Bounds>,
                       ECS::Read<RenderWorldTransform>,
                       ECS::Read<PreviousSimulationWorldTransform>,
                       ECS::Read<EntityLifecycleState>>()
            .Each([&snapshot, &registry](ECS::EntityHandle entity,
                              const Mesh& mesh,
                              const MaterialSlots& materialSlots,
                              const Visibility& visibility,
                              const Bounds& bounds,
                              const RenderWorldTransform& transform,
                              const PreviousSimulationWorldTransform& previousTransform,
                              const EntityLifecycleState& lifecycle)
            {
                if (!IsAliveForSnapshot(lifecycle))
                {
                    return;
                }

                FrozenSceneMesh frozenMesh;
                frozenMesh.id = MakeFrozenSceneObjectId(
                    snapshot.sceneRuntimeId, entity, FrozenSceneObjectType::Mesh);
                frozenMesh.sourceEntity = entity;
                frozenMesh.source = mesh;
                frozenMesh.materialSlotsSource = materialSlots;
                frozenMesh.visibility = visibility;
                frozenMesh.visibilityWriteVersion =
                    registry.GetFragmentWriteVersion<Visibility>(entity);
                frozenMesh.bounds = bounds;
                frozenMesh.worldTransform = transform.matrix;
                frozenMesh.previousSimulationWorldTransform = previousTransform.matrix;
                frozenMesh.transformSourceRevision = transform.sourceRevision;
                frozenMesh.previousSimulationSourceRevision = previousTransform.sourceRevision;
                const uint32 materialCount = ClampedMaterialSlotCount(materialSlots);
                frozenMesh.materialSlots.reserve(materialCount);
                for (uint32 slot = 0; slot < materialCount; ++slot)
                {
                    frozenMesh.materialSlots.push_back({
                        .id = MakeFrozenSceneObjectId(
                            snapshot.sceneRuntimeId,
                            entity,
                            FrozenSceneObjectType::MaterialSlot,
                            slot),
                        .source = materialSlots.values[slot],
                    });
                }
                if (registry.Has<SkinnedMeshBinding>(entity) &&
                    registry.IsFragmentEnabled<SkinnedMeshBinding>(entity))
                {
                    const SkinnedMeshBinding* binding =
                        registry.TryGet<SkinnedMeshBinding>(entity);
                    if (binding != nullptr)
                    {
                        frozenMesh.skinningBinding = *binding;
                    }
                }
                snapshot.meshes.push_back(std::move(frozenMesh));
            });
    });

    BuildCategory(m_lights,
                  std::array{registryId, structure, lifecycle, renderTransform, visibility,
                    registry.GetFragmentWriteVersion<Light>()},
                  snapshot.lights, [&]
    {
        registry.Query<ECS::Read<Light>,
                       ECS::Read<Visibility>,
                       ECS::Read<RenderWorldTransform>,
                       ECS::Read<EntityLifecycleState>>()
            .Each([&snapshot](ECS::EntityHandle entity,
                              const Light& light,
                              const Visibility& visibility,
                              const RenderWorldTransform& transform,
                              const EntityLifecycleState& lifecycle)
            {
                if (!IsAliveForSnapshot(lifecycle))
                {
                    return;
                }

                snapshot.lights.push_back({
                    .id = MakeFrozenSceneObjectId(
                        snapshot.sceneRuntimeId, entity, FrozenSceneObjectType::Light),
                    .sourceEntity = entity,
                    .source = light,
                    .visibility = visibility,
                    .worldTransform = transform.matrix,
                    .transformSourceRevision = transform.sourceRevision,
                });
            });
    });

    BuildCategory(m_skyboxes,
                  std::array{registryId, structure, lifecycle,
                    registry.GetFragmentWriteVersion<Skybox>()},
                  snapshot.skyboxes, [&]
    {
        registry.Query<ECS::Read<Skybox>, ECS::Read<EntityLifecycleState>>()
            .Each([&snapshot, &registry](ECS::EntityHandle entity,
                                         const Skybox& skybox,
                                         const EntityLifecycleState& lifecycle)
            {
                if (!IsAliveForSnapshot(lifecycle))
                {
                    return;
                }

                snapshot.skyboxes.push_back({
                    .id = MakeFrozenSceneObjectId(
                        snapshot.sceneRuntimeId, entity, FrozenSceneObjectType::Skybox),
                    .sourceEntity = entity,
                    .source = skybox,
                    .skyboxWriteVersion =
                        registry.GetFragmentWriteVersion<Skybox>(entity),
                });
            });
    });

    BuildCategory(m_reflectionProbes,
                  std::array{registryId, structure, lifecycle, renderTransform, visibility,
                    registry.GetFragmentWriteVersion<ReflectionProbe>()},
                  snapshot.reflectionProbes, [&]
    {
        registry.Query<ECS::Read<ReflectionProbe>,
                       ECS::Read<Visibility>,
                       ECS::Read<RenderWorldTransform>,
                       ECS::Read<EntityLifecycleState>>()
            .Each([&snapshot, &registry](ECS::EntityHandle entity,
                                         const ReflectionProbe& probe,
                                         const Visibility& visibility,
                                         const RenderWorldTransform& transform,
                                         const EntityLifecycleState& lifecycle)
            {
                if (!IsAliveForSnapshot(lifecycle))
                {
                    return;
                }

                snapshot.reflectionProbes.push_back({
                    .id = MakeFrozenSceneObjectId(
                        snapshot.sceneRuntimeId, entity, FrozenSceneObjectType::Probe),
                    .sourceEntity = entity,
                    .source = probe,
                    .visibility = visibility,
                    .worldTransform = transform.matrix,
                    .transformSourceRevision = transform.sourceRevision,
                    .visibilityWriteVersion =
                        registry.GetFragmentWriteVersion<Visibility>(entity),
                });
            });
    });

    // Camera selection is deterministic: highest priority wins; equal priority
    // resolves to the lowest generation-qualified EntityHandle.
    if (!snapshot.cameras.empty())
    {
        const auto selected = std::min_element(
            snapshot.cameras.begin(),
            snapshot.cameras.end(),
            [](const FrozenSceneCamera& lhs, const FrozenSceneCamera& rhs)
            {
                return lhs.source.priority != rhs.source.priority ?
                           lhs.source.priority > rhs.source.priority :
                           lhs.id.entity < rhs.id.entity;
            });
        snapshot.selectedCamera = selected->id;
    }

    return snapshot;
}
} // namespace RVX::SceneECS
