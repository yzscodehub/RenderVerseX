#include "Scene/ECS/TransformHierarchy.h"

#include "ECS/Query.h"
#include "Scene/ECS/TransformMath.h"

#include <algorithm>
#include <limits>
#include <unordered_set>

namespace RVX::SceneECS
{
namespace
{
    template<std::size_t Count>
    bool CanReuseVersions(const std::array<uint64, Count>& versions)
    {
        return versions[0] != 0 && versions[1] != 0 &&
            std::ranges::find(versions, std::numeric_limits<uint64>::max()) == versions.end();
    }

    // Each version tuple starts with the runtime, structural journal and
    // source pool. Membership changes (including enable toggles) are structural.
    template<std::size_t Count>
    bool OnlySourceChanged(const std::optional<std::array<uint64, Count>>& prior,
                           std::array<uint64, Count> current)
    {
        if (!prior || !CanReuseVersions(current) || current[2] <= (*prior)[2])
            return false;
        current[2] = (*prior)[2];
        return current == *prior;
    }

    template<ECS::Fragment T>
    std::vector<ECS::EntityHandle> CollectEnabledEntities(ECS::Registry& registry,
                                                          uint64 unchangedThrough = 0)
    {
        if (unchangedThrough != 0)
        {
            const auto changed = registry.GetSingleFragmentWriterSince<T>(unchangedThrough);
            if (changed.IsValid() && registry.IsEnabled(changed) &&
                registry.IsFragmentEnabled<T>(changed))
                return {changed};
        }

        std::vector<ECS::EntityHandle> entities;
        registry.Query<T>().Each(
            [&](ECS::EntityHandle entity, const T&)
            {
                if (unchangedThrough != 0)
                {
                    const uint64 version = registry.GetFragmentWriteVersion<T>(entity);
                    if (version != 0 && version <= unchangedThrough)
                        return;
                }
                entities.push_back(entity);
            });
        std::sort(entities.begin(), entities.end());
        return entities;
    }
} // namespace

TransformHierarchy::TransformHierarchy(ECS::Registry& registry)
    : m_registry(&registry)
{
}

ECS::SceneRuntimeId TransformHierarchy::GetSceneRuntimeId() const
{
    return m_registry != nullptr ? m_registry->GetSceneRuntimeId() : ECS::SceneRuntimeId{};
}

ECS::EntityHandle TransformHierarchy::GetParent(ECS::EntityHandle entity) const
{
    if (m_registry == nullptr || !m_registry->IsAlive(entity))
    {
        return ECS::EntityHandle::Invalid();
    }

    const ParentRelation* relation = m_registry->TryGet<ParentRelation>(entity);
    return relation != nullptr ? relation->parent : ECS::EntityHandle::Invalid();
}

std::vector<ECS::EntityHandle> TransformHierarchy::GetChildren(ECS::EntityHandle parent) const
{
    std::vector<ECS::EntityHandle> children;
    if (m_registry == nullptr || !m_registry->IsAlive(parent))
    {
        return children;
    }

    m_registry->Query<ECS::Read<ParentRelation>>().EachIncludingAllDisabled(
        [parent, &children](ECS::EntityHandle child, const ParentRelation& relation)
        {
            if (relation.parent == parent)
            {
                children.push_back(child);
            }
        });
    std::sort(children.begin(), children.end());
    return children;
}

bool TransformHierarchy::SetLocalTransform(ECS::EntityHandle entity,
                                           const LocalTransform& transform)
{
    if (m_registry == nullptr)
    {
        return false;
    }

    return m_registry->Write<LocalTransform>(
        entity,
        [&transform](LocalTransform& target)
        {
            const uint64 nextRevision = target.revision + 1u;
            target = transform;
            target.revision = nextRevision;
        });
}

SetWorldPoseResult TransformHierarchy::SetWorldPose(ECS::EntityHandle entity,
                                                     const Vec3& worldTranslation,
                                                     const Quat& worldRotation)
{
    if (m_registry == nullptr || !m_registry->IsAlive(entity))
    {
        return SetWorldPoseResult::InvalidEntity;
    }
    if (!std::isfinite(worldTranslation.x) || !std::isfinite(worldTranslation.y) ||
        !std::isfinite(worldTranslation.z) || !std::isfinite(worldRotation.w) ||
        !std::isfinite(worldRotation.x) || !std::isfinite(worldRotation.y) ||
        !std::isfinite(worldRotation.z) ||
        glm::dot(worldRotation, worldRotation) <= 0.000001f)
    {
        return SetWorldPoseResult::InvalidPose;
    }
    if (!m_registry->Has<LocalTransform>(entity) ||
        !m_registry->Has<SimulationWorldTransform>(entity))
    {
        return SetWorldPoseResult::MissingTransform;
    }

    // A root's world pose is its local pose. Preserve authored scale exactly:
    // decomposing the rotated basis on every fixed-camera tick can accumulate
    // roundoff and eventually change both the projection and frustum planes.
    const ECS::EntityHandle parent = GetParent(entity);
    if (!parent.IsValid())
    {
        const auto* local = m_registry->TryGet<LocalTransform>(entity);
        if (local == nullptr)
        {
            return SetWorldPoseResult::MissingTransform;
        }
        LocalTransform requested = *local;
        requested.translation = worldTranslation;
        requested.rotation = glm::normalize(worldRotation);
        return SetLocalTransform(entity, requested) ? SetWorldPoseResult::Applied
                                                     : SetWorldPoseResult::MutationRejected;
    }

    // Convert from a current resolved hierarchy state. This makes a
    // teleport in the same substep use the parent pose seen by the simulation rather
    // than a stale local-space approximation.
    ResolveSimulationTransforms();
    const SimulationWorldTransform* currentWorld =
        m_registry->TryGet<SimulationWorldTransform>(entity);
    if (currentWorld == nullptr)
    {
        return SetWorldPoseResult::MissingTransform;
    }

    LocalTransform requestedWorld;
    DecomposeLocalTransformMatrix(currentWorld->matrix, requestedWorld);
    requestedWorld.translation = worldTranslation;
    requestedWorld.rotation = glm::normalize(worldRotation);
    const Mat4 requestedWorldMatrix = MakeLocalTransformMatrix(requestedWorld);

    LocalTransform requestedLocal;
    const SimulationWorldTransform* parentWorld =
        m_registry->TryGet<SimulationWorldTransform>(parent);
    if (parentWorld == nullptr)
    {
        return SetWorldPoseResult::MissingTransform;
    }
    if (!TryMakeKeepWorldLocalTransform(
            parentWorld->matrix, requestedWorldMatrix, requestedLocal))
    {
        return SetWorldPoseResult::NonInvertibleParent;
    }

    return SetLocalTransform(entity, requestedLocal) ? SetWorldPoseResult::Applied
                                                       : SetWorldPoseResult::MutationRejected;
}

ReparentResult TransformHierarchy::Reparent(ECS::EntityHandle child,
                                            ECS::EntityHandle parent,
                                            ReparentMode mode)
{
    if (m_registry == nullptr || !m_registry->IsAlive(child))
    {
        return ReparentResult::InvalidChild;
    }
    if (parent.IsValid() && !m_registry->IsAlive(parent))
    {
        return ReparentResult::InvalidParent;
    }
    if (child == parent)
    {
        return ReparentResult::SelfParent;
    }
    if (!m_registry->Has<LocalTransform>(child) ||
        !m_registry->Has<SimulationWorldTransform>(child) ||
        (parent.IsValid() &&
         (!m_registry->Has<LocalTransform>(parent) ||
          !m_registry->Has<SimulationWorldTransform>(parent))))
    {
        return ReparentResult::MissingTransform;
    }
    if (parent.IsValid() && WouldCreateCycle(child, parent))
    {
        return ReparentResult::Cycle;
    }

    const ECS::EntityHandle currentParent = GetParent(child);
    if (currentParent == parent)
    {
        return ReparentResult::Applied;
    }

    ResolveSimulationTransforms();

    LocalTransform keepWorldLocal;
    if (mode == ReparentMode::KeepWorld)
    {
        const SimulationWorldTransform* childWorld =
            m_registry->TryGet<SimulationWorldTransform>(child);
        if (childWorld == nullptr)
        {
            return ReparentResult::MissingTransform;
        }

        if (parent.IsValid())
        {
            const SimulationWorldTransform* parentWorld =
                m_registry->TryGet<SimulationWorldTransform>(parent);
            if (parentWorld == nullptr ||
                !TryMakeKeepWorldLocalTransform(parentWorld->matrix,
                                                childWorld->matrix,
                                                keepWorldLocal))
            {
                return ReparentResult::NonInvertibleParent;
            }
        }
        else
        {
            DecomposeLocalTransformMatrix(childWorld->matrix, keepWorldLocal);
        }
    }

    bool topologyChanged = false;
    if (parent.IsValid())
    {
        if (m_registry->Has<ParentRelation>(child))
        {
            topologyChanged = m_registry->Write<ParentRelation>(
                child,
                [parent](ParentRelation& relation)
                {
                    relation.parent = parent;
                });
        }
        else
        {
            topologyChanged = m_registry->Add<ParentRelation>(child, {.parent = parent});
        }
    }
    else if (m_registry->Has<ParentRelation>(child))
    {
        topologyChanged = m_registry->Remove<ParentRelation>(child);
    }
    else
    {
        topologyChanged = true;
    }

    if (!topologyChanged)
    {
        return ReparentResult::MutationRejected;
    }
    if (mode == ReparentMode::KeepWorld && !SetLocalTransform(child, keepWorldLocal))
    {
        return ReparentResult::MutationRejected;
    }

    ResolveSimulationTransforms();
    return ReparentResult::Applied;
}

ReparentResult TransformHierarchy::Detach(ECS::EntityHandle child, ReparentMode mode)
{
    return Reparent(child, ECS::EntityHandle::Invalid(), mode);
}

template<ECS::Fragment... Fragments>
std::array<uint64, sizeof...(Fragments) + 2> TransformHierarchy::ReadVersions() const
{
    return {m_registry->GetSceneRuntimeId().GetValue(),
            m_registry->GetStructuralJournal().GetNextSequence(),
            m_registry->GetFragmentWriteVersion<Fragments>()...};
}

void TransformHierarchy::InvalidateStaticReuse() noexcept
{
    m_resolvedVersions.reset();
    m_previousVersions.reset();
    m_renderVersions.reset();
}

TransformResolveStats TransformHierarchy::BeginSimulationFrame()
{
    return BeginSimulationFrameForTick(false);
}

TransformResolveStats TransformHierarchy::BeginSimulationFrameForTick(bool allowReuse)
{
    TransformResolveStats stats = ResolveSimulationTransformsForTick(allowReuse);
    if (m_registry == nullptr || !m_registry->IsOwnerThread())
    {
        return stats;
    }

    bool reusable = allowReuse && m_resolvedVersions.has_value();
    const auto current = ReadVersions<SimulationWorldTransform, PreviousSimulationWorldTransform>();
    if (reusable && m_previousVersions == current)
    {
        ++m_staticPreviousReuseCount;
        return stats;
    }
    const uint64 unchangedThrough = reusable && OnlySourceChanged(m_previousVersions, current)
        ? (*m_previousVersions)[2] : 0;
    m_previousVersions.reset();

    const std::vector<ECS::EntityHandle> entities =
        CollectEnabledEntities<SimulationWorldTransform>(*m_registry, unchangedThrough);
    for (ECS::EntityHandle entity : entities)
    {
        const SimulationWorldTransform* simulation =
            m_registry->TryGet<SimulationWorldTransform>(entity);
        const PreviousSimulationWorldTransform* previous =
            m_registry->TryGet<PreviousSimulationWorldTransform>(entity);
        if (simulation == nullptr || previous == nullptr)
        {
            reusable = false;
            continue;
        }
        reusable = reusable && simulation->revision != 0;
        if (previous->sourceRevision == simulation->revision)
        {
            continue;
        }

        const bool copied = m_registry->Write<PreviousSimulationWorldTransform>(
            entity,
            [simulation](PreviousSimulationWorldTransform& target)
            {
                target.matrix = simulation->matrix;
                target.sourceRevision = simulation->revision;
            });
        reusable = reusable && copied;
    }
    if (reusable)
    {
        const auto versions =
            ReadVersions<SimulationWorldTransform, PreviousSimulationWorldTransform>();
        if (CanReuseVersions(versions))
        {
            m_previousVersions = versions;
        }
    }
    return stats;
}

TransformResolveStats TransformHierarchy::ResolveSimulationTransforms()
{
    return ResolveSimulationTransformsForTick(false);
}

TransformResolveStats TransformHierarchy::ResolveSimulationTransformsForTick(bool allowReuse)
{
    TransformResolveStats stats;
    if (m_registry == nullptr || !m_registry->IsOwnerThread())
    {
        return stats;
    }

    const auto current = ReadVersions<LocalTransform, ParentRelation, SimulationWorldTransform>();
    if (allowReuse && m_resolvedVersions == current)
    {
        ++m_staticResolveReuseCount;
        return m_reusedResolveStats;
    }
    ECS::EntityHandle isolated = ECS::EntityHandle::Invalid();
    if (allowReuse && OnlySourceChanged(m_resolvedVersions, current) &&
        m_reusedResolveStats.unchangedCount != 0)
    {
        const auto changed =
            m_registry->GetSingleFragmentWriterSince<LocalTransform>((*m_resolvedVersions)[2]);
        // GetChildren includes disabled entities and disabled ParentRelation
        // fragments. An enabled descendant can still depend on such an edge.
        if (changed.IsValid() && m_registry->IsEnabled(changed) &&
            m_registry->IsFragmentEnabled<LocalTransform>(changed) &&
            !GetParent(changed).IsValid() && GetChildren(changed).empty())
            isolated = changed;
    }
    m_resolvedVersions.reset();

    std::vector<ECS::EntityHandle> entities;
    if (isolated.IsValid())
    {
        // Preserve the previous traversal count, including disabled ancestors.
        stats = m_reusedResolveStats;
        --stats.unchangedCount;
        entities.push_back(isolated);
    }
    else
    {
        entities = CollectEnabledEntities<LocalTransform>(*m_registry);
        stats.entityCount = static_cast<uint32>(entities.size());
    }

    bool complete = true;
    std::unordered_map<ECS::EntityHandle, ResolveState> states;
    states.reserve(entities.size());
    for (ECS::EntityHandle entity : entities)
    {
        complete = ResolveOne(entity, states, stats) == ResolveState::Resolved && complete;
    }

    if (allowReuse && complete)
    {
        const auto versions = ReadVersions<LocalTransform, ParentRelation, SimulationWorldTransform>();
        if (CanReuseVersions(versions))
        {
            m_resolvedVersions = versions;
            // Recursion may also have visited disabled ancestors. Retain the
            // successful traversal count, which may exceed the enabled roots.
            m_reusedResolveStats = {
                .entityCount = stats.entityCount,
                .unchangedCount = stats.resolvedCount + stats.unchangedCount,
            };
        }
    }
    return stats;
}

uint32 TransformHierarchy::SynchronizeRenderWorldTransforms()
{
    return SynchronizeRenderWorldTransformsForTick(false);
}

uint32 TransformHierarchy::SynchronizeRenderWorldTransformsForTick(bool allowReuse)
{
    if (m_registry == nullptr || !m_registry->IsOwnerThread())
    {
        return 0;
    }

    bool reusable = allowReuse && m_resolvedVersions.has_value();
    const auto current = ReadVersions<SimulationWorldTransform, RenderWorldTransform>();
    if (reusable && m_renderVersions == current)
    {
        ++m_staticRenderReuseCount;
        return 0;
    }
    const uint64 unchangedThrough = reusable && OnlySourceChanged(m_renderVersions, current)
        ? (*m_renderVersions)[2] : 0;
    m_renderVersions.reset();

    uint32 synchronizedCount = 0;
    const std::vector<ECS::EntityHandle> entities =
        CollectEnabledEntities<SimulationWorldTransform>(*m_registry, unchangedThrough);
    for (ECS::EntityHandle entity : entities)
    {
        const SimulationWorldTransform* simulation =
            m_registry->TryGet<SimulationWorldTransform>(entity);
        const RenderWorldTransform* render =
            m_registry->TryGet<RenderWorldTransform>(entity);
        if (simulation == nullptr || render == nullptr)
        {
            reusable = false;
            continue;
        }
        reusable = reusable && simulation->revision != 0;
        if (render->sourceRevision == simulation->revision)
        {
            continue;
        }

        if (m_registry->Write<RenderWorldTransform>(
                entity,
                [simulation](RenderWorldTransform& target)
                {
                    target.matrix = simulation->matrix;
                    target.sourceRevision = simulation->revision;
                }))
        {
            ++synchronizedCount;
        }
        else
        {
            reusable = false;
        }
    }
    if (reusable)
    {
        const auto versions = ReadVersions<SimulationWorldTransform, RenderWorldTransform>();
        if (CanReuseVersions(versions))
        {
            m_renderVersions = versions;
        }
    }
    return synchronizedCount;
}

bool TransformHierarchy::WouldCreateCycle(ECS::EntityHandle child,
                                          ECS::EntityHandle parent) const
{
    if (m_registry == nullptr)
    {
        return false;
    }

    std::unordered_set<ECS::EntityHandle> visited;
    ECS::EntityHandle current = parent;
    while (current.IsValid())
    {
        if (current == child || !visited.insert(current).second)
        {
            return true;
        }
        if (!m_registry->IsAlive(current))
        {
            return false;
        }

        const ParentRelation* relation = m_registry->TryGet<ParentRelation>(current);
        current = relation != nullptr ? relation->parent : ECS::EntityHandle::Invalid();
    }
    return false;
}

TransformHierarchy::ResolveState TransformHierarchy::ResolveOne(
    ECS::EntityHandle entity,
    std::unordered_map<ECS::EntityHandle, ResolveState>& states,
    TransformResolveStats& stats)
{
    const auto existing = states.find(entity);
    if (existing != states.end())
    {
        if (existing->second == ResolveState::Visiting)
        {
            ++stats.cycleCount;
            return ResolveState::Failed;
        }
        return existing->second;
    }
    if (m_registry == nullptr || !m_registry->IsAlive(entity))
    {
        ++stats.invalidParentCount;
        return ResolveState::Failed;
    }

    states.emplace(entity, ResolveState::Visiting);

    const LocalTransform* local = m_registry->TryGet<LocalTransform>(entity);
    const SimulationWorldTransform* currentWorld =
        m_registry->TryGet<SimulationWorldTransform>(entity);
    if (local == nullptr || currentWorld == nullptr)
    {
        states[entity] = ResolveState::Failed;
        return ResolveState::Failed;
    }

    const ParentRelation* relation = m_registry->TryGet<ParentRelation>(entity);
    const ECS::EntityHandle parent =
        relation != nullptr ? relation->parent : ECS::EntityHandle::Invalid();
    const uint64 parentWriteVersion =
        m_registry->GetFragmentWriteVersion<ParentRelation>(entity);

    const SimulationWorldTransform* parentWorld = nullptr;
    uint64 parentWorldRevision = 0;
    if (parent.IsValid())
    {
        if (!m_registry->IsAlive(parent) ||
            ResolveOne(parent, states, stats) != ResolveState::Resolved)
        {
            ++stats.invalidParentCount;
            states[entity] = ResolveState::Failed;
            return ResolveState::Failed;
        }

        parentWorld = m_registry->TryGet<SimulationWorldTransform>(parent);
        if (parentWorld == nullptr)
        {
            ++stats.invalidParentCount;
            states[entity] = ResolveState::Failed;
            return ResolveState::Failed;
        }
        parentWorldRevision = parentWorld->revision;
    }

    const uint64 localWriteVersion =
        m_registry->GetFragmentWriteVersion<LocalTransform>(entity);
    const bool requiresUpdate =
        currentWorld->revision == 0 ||
        currentWorld->sourceLocalRevision != local->revision ||
        currentWorld->sourceLocalWriteVersion != localWriteVersion ||
        currentWorld->sourceParentWriteVersion != parentWriteVersion ||
        currentWorld->sourceParentWorldRevision != parentWorldRevision ||
        currentWorld->resolvedParent != parent;

    if (requiresUpdate)
    {
        Mat4 worldMatrix = MakeLocalTransformMatrix(*local);
        if (parentWorld != nullptr)
        {
            worldMatrix = parentWorld->matrix * worldMatrix;
        }
        const uint64 worldRevision = m_nextSimulationWorldRevision++;
        if (!m_registry->Write<SimulationWorldTransform>(
                entity,
                [&worldMatrix,
                 localRevision = local->revision,
                 localWriteVersion,
                 parentWriteVersion,
                 parentWorldRevision,
                 parent,
                 worldRevision](SimulationWorldTransform& target)
                {
                    target.matrix = worldMatrix;
                    target.revision = worldRevision;
                    target.sourceLocalRevision = localRevision;
                    target.sourceLocalWriteVersion = localWriteVersion;
                    target.sourceParentWriteVersion = parentWriteVersion;
                    target.sourceParentWorldRevision = parentWorldRevision;
                    target.resolvedParent = parent;
                }))
        {
            states[entity] = ResolveState::Failed;
            return ResolveState::Failed;
        }
        ++stats.resolvedCount;
    }
    else
    {
        ++stats.unchangedCount;
    }

    states[entity] = ResolveState::Resolved;
    return ResolveState::Resolved;
}
} // namespace RVX::SceneECS
