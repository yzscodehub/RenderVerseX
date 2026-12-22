#include "Scene/ECS/SceneSpatialIndex.h"

#include "ECS/ECS.h"
#include "Scene/ECS/Fragments.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace RVX::SceneECS
{
namespace
{
    bool SameBounds(const AABB& left, const AABB& right)
    {
        return glm::all(glm::equal(left.GetMin(), right.GetMin())) &&
               glm::all(glm::equal(left.GetMax(), right.GetMax()));
    }

    bool FiniteVector(const Vec3& value)
    {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    }

    bool CanReuseBounds(const Bounds& bounds, const RenderWorldTransform& transform, const AABB& world)
    {
        if (!transform.sourceRevision || transform.sourceRevision == std::numeric_limits<uint64>::max() ||
            !FiniteVector(bounds.center) || !FiniteVector(bounds.extents) ||
            !world.IsValid() || !FiniteVector(world.GetMin()) || !FiniteVector(world.GetMax()))
            return false;
        for (int column = 0; column < 4; ++column)
        {
            const auto& value = transform.matrix[column];
            if (!FiniteVector(Vec3(value)) || value.w != (column == 3 ? 1.0f : 0.0f))
                return false;
        }
        return true;
    }

    void SortResults(std::vector<SpatialQueryResult>& results)
    {
        std::sort(results.begin(),
                  results.end(),
                  [](const SpatialQueryResult& left, const SpatialQueryResult& right)
                  {
                      return left.id.entity < right.id.entity;
                  });
    }
} // namespace

SceneSpatialIndex::SceneSpatialIndex(ECS::Registry& registry)
    : m_registry(&registry)
    , m_sceneRuntimeId(registry.GetSceneRuntimeId())
{
}

SceneSpatialIndex::SyncVersions SceneSpatialIndex::ReadVersions() const
{
    return {m_registry->GetSceneRuntimeId().GetValue(),
            m_registry->GetStructuralJournal().GetNextSequence(),
            m_registry->GetFragmentWriteVersion<Bounds>(),
            m_registry->GetFragmentWriteVersion<RenderWorldTransform>(),
            m_registry->GetFragmentWriteVersion<Active>(),
            m_registry->GetFragmentWriteVersion<Layer>(),
            m_registry->GetFragmentWriteVersion<EntityLifecycleState>()};
}

SpatialSynchronizeStats SceneSpatialIndex::Synchronize()
{
    return SynchronizeForTick(false);
}

SpatialSynchronizeStats SceneSpatialIndex::SynchronizeForTick(bool allowReuse)
{
    SpatialSynchronizeStats stats;
    if (m_registry != nullptr && !m_registry->IsOwnerThread())
    {
        return stats;
    }
    if (m_registry == nullptr || m_sceneRuntimeId != m_registry->GetSceneRuntimeId())
    {
        stats.removed = static_cast<uint32>(m_entries.size());
        m_entries.clear();
        m_synchronizedVersions.reset();
        return stats;
    }

    if (allowReuse && m_synchronizedVersions)
    {
        const SyncVersions current = ReadVersions();
        if (*m_synchronizedVersions == current)
        {
            ++m_staticSynchronizeReuseCount;
            stats.indexed = static_cast<uint32>(m_entries.size());
            stats.unchanged = stats.indexed;
            return stats;
        }

        // Enablement and membership changes advance the structural journal.
        // No other component or structural version may change on this path.
        constexpr size_t transformIndex = 3;
        const uint64 previous = (*m_synchronizedVersions)[transformIndex];
        const uint64 latest = current[transformIndex];
        SyncVersions expected = *m_synchronizedVersions;
        expected[transformIndex] = latest;
        if (previous != 0 && latest > previous && latest != std::numeric_limits<uint64>::max() &&
            current == expected)
        {
            const auto entity = m_registry->GetSingleFragmentWriterSince<RenderWorldTransform>(previous);
            const auto found = m_entries.find(entity);
            if (entity.IsValid() && found != m_entries.end() && m_registry->IsEnabled(entity) &&
                m_registry->IsFragmentEnabled<Bounds>(entity) &&
                m_registry->IsFragmentEnabled<RenderWorldTransform>(entity) &&
                m_registry->IsFragmentEnabled<Active>(entity) &&
                m_registry->IsFragmentEnabled<Layer>(entity) &&
                m_registry->IsFragmentEnabled<EntityLifecycleState>(entity))
            {
                const auto& bounds = *m_registry->TryGet<Bounds>(entity);
                const auto& transform = *m_registry->TryGet<RenderWorldTransform>(entity);
                const auto& active = *m_registry->TryGet<Active>(entity);
                const auto& layer = *m_registry->TryGet<Layer>(entity);
                const auto& lifecycle = *m_registry->TryGet<EntityLifecycleState>(entity);
                Entry& entry = found->second;
                const AABB world = MakeWorldBounds(bounds.center, bounds.extents, transform.matrix);
                if (active.value && lifecycle.phase == EntityLifecyclePhase::Alive &&
                    layer.value == entry.value.layer && entry.transformWriteVersion != 0 &&
                    entry.transformWriteVersion <= previous && CanReuseBounds(bounds, transform, world))
                {
                    // The full path counts a changed write version even
                    // when the resulting world bounds compare equal.
                    entry.value.worldBounds = world;
                    entry.transformWriteVersion = latest;
                    m_synchronizedVersions = current;
                    stats.indexed = static_cast<uint32>(m_entries.size());
                    stats.updated = 1;
                    stats.unchanged = stats.indexed - 1;
                    return stats;
                }
            }
        }
    }
    m_synchronizedVersions.reset();
    bool reusable = allowReuse;

    std::unordered_map<ECS::EntityHandle, Entry> synchronized;
    synchronized.reserve(m_entries.size());
    m_registry
        ->Query<ECS::Read<Bounds>,
                 ECS::Read<RenderWorldTransform>,
                 ECS::Read<Active>,
                 ECS::Read<Layer>,
                 ECS::Read<EntityLifecycleState>>()
        .Each([this, &synchronized, &stats, &reusable](ECS::EntityHandle entity,
                                            const Bounds& bounds,
                                            const RenderWorldTransform& transform,
                                            const Active& active,
                                            const Layer& layer,
                                            const EntityLifecycleState& lifecycle)
        {
            if (!active.value || lifecycle.phase != EntityLifecyclePhase::Alive)
            {
                return;
            }

            Entry entry;
            entry.value.id = {.sceneRuntimeId = m_sceneRuntimeId, .entity = entity};
            entry.value.worldBounds = MakeWorldBounds(bounds.center, bounds.extents, transform.matrix);
            reusable = reusable && CanReuseBounds(bounds, transform, entry.value.worldBounds);
            entry.value.layer = layer.value;
            entry.boundsWriteVersion = m_registry->GetFragmentWriteVersion<Bounds>(entity);
            entry.transformWriteVersion =
                m_registry->GetFragmentWriteVersion<RenderWorldTransform>(entity);
            entry.activeWriteVersion = m_registry->GetFragmentWriteVersion<Active>(entity);
            entry.layerWriteVersion = m_registry->GetFragmentWriteVersion<Layer>(entity);
            entry.lifecycleWriteVersion =
                m_registry->GetFragmentWriteVersion<EntityLifecycleState>(entity);

            const auto previous = m_entries.find(entity);
            if (previous == m_entries.end())
            {
                ++stats.inserted;
            }
            else if (previous->second.boundsWriteVersion != entry.boundsWriteVersion ||
                     previous->second.transformWriteVersion != entry.transformWriteVersion ||
                     previous->second.activeWriteVersion != entry.activeWriteVersion ||
                     previous->second.layerWriteVersion != entry.layerWriteVersion ||
                     previous->second.lifecycleWriteVersion != entry.lifecycleWriteVersion ||
                     !SameBounds(previous->second.value.worldBounds, entry.value.worldBounds) ||
                     previous->second.value.layer != entry.value.layer)
            {
                ++stats.updated;
            }
            else
            {
                ++stats.unchanged;
            }

            synchronized.emplace(entity, std::move(entry));
        });

    for (const auto& [entity, ignored] : m_entries)
    {
        (void)ignored;
        if (!synchronized.contains(entity))
        {
            ++stats.removed;
        }
    }

    m_entries.swap(synchronized);
    stats.indexed = static_cast<uint32>(m_entries.size());
    if (reusable)
    {
        const auto versions = ReadVersions();
        if (versions[0] != 0 && versions[1] != 0 &&
            std::ranges::find(versions, std::numeric_limits<uint64>::max()) == versions.end())
        {
            m_synchronizedVersions = versions;
        }
    }
    return stats;
}

std::vector<SpatialQueryResult> SceneSpatialIndex::QueryAabb(const AABB& bounds,
                                                              uint32 layerMask) const
{
    std::vector<SpatialQueryResult> results;
    if (!bounds.IsValid())
    {
        return results;
    }

    for (const auto& [entity, entry] : m_entries)
    {
        (void)entity;
        if (IsLayerSelected(entry.value.layer, layerMask) &&
            entry.value.worldBounds.Overlaps(bounds))
        {
            results.push_back(entry.value);
        }
    }
    SortResults(results);
    return results;
}

std::vector<SpatialQueryResult> SceneSpatialIndex::QueryPoint(const Vec3& point,
                                                               uint32 layerMask) const
{
    std::vector<SpatialQueryResult> results;
    for (const auto& [entity, entry] : m_entries)
    {
        (void)entity;
        if (IsLayerSelected(entry.value.layer, layerMask) &&
            entry.value.worldBounds.Contains(point))
        {
            results.push_back(entry.value);
        }
    }
    SortResults(results);
    return results;
}

bool SceneSpatialIndex::IsLayerSelected(uint32 layer, uint32 mask)
{
    return layer < 32u && (mask & (1u << layer)) != 0u;
}

AABB SceneSpatialIndex::MakeWorldBounds(const Vec3& center,
                                        const Vec3& extents,
                                        const Mat4& worldTransform)
{
    const Vec3 safeExtents = glm::max(glm::abs(extents), Vec3(0.0f));
    const AABB local(center - safeExtents, center + safeExtents);
    return local.Transformed(worldTransform);
}
} // namespace RVX::SceneECS
