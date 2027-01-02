#include "Scene/ECS/FragmentOwners.h"

#include "Core/Log.h"
#include "Scene/ECS/SceneEcsRuntime.h"

#include <algorithm>

namespace RVX::SceneECS
{
CleanupDomainMask FragmentOwners::Add(std::string name, std::vector<OwnedFragment> fragments, uint64 scopeId)
{
    for (const OwnedFragment& fragment : fragments)
    {
        if (const Owner* owner = Find(fragment.type))
        {
            RVX_SCENE_ERROR("Modules '{}' and '{}' both own the fragment {}", owner->name, name, fragment.type.name());
            return 0;
        }
    }

    CleanupDomainMask free = RVX_MODULE_CLEANUP_DOMAINS;
    for (const Owner& owner : m_owners)
    {
        free &= ~owner.domain;
    }
    const CleanupDomainMask domain = free & (~free + 1u);
    if (domain == 0)
    {
        RVX_SCENE_ERROR("Module '{}' cannot own fragments, too many modules do already", name);
        return 0;
    }
    m_owners.push_back({std::move(name), domain, std::move(fragments), scopeId});
    return domain;
}

void FragmentOwners::RemoveScope(uint64 scopeId)
{
    std::erase_if(m_owners, [scopeId](const Owner& owner) { return owner.scopeId == scopeId; });
}

bool FragmentOwners::Accepts(std::type_index fragment) const
{
    if (Find(fragment) != nullptr)
    {
        return true;
    }
    RVX_SCENE_ERROR("No module owns the fragment {}. Add its module to the engine.", fragment.name());
    return false;
}

CleanupDomainMask FragmentOwners::FindDomains(const ECS::Registry& registry, ECS::EntityHandle entity) const
{
    CleanupDomainMask domains = 0;
    for (const Owner& owner : m_owners)
    {
        if (std::ranges::any_of(owner.fragments,
                                [&](const OwnedFragment& fragment) { return fragment.isOn(registry, entity); }))
        {
            domains |= owner.domain;
        }
    }
    return domains;
}

std::string FragmentOwners::GetNames(CleanupDomainMask domains) const
{
    std::string names;
    for (const Owner& owner : m_owners)
    {
        if ((owner.domain & domains) != 0)
        {
            names += names.empty() ? owner.name : ", " + owner.name;
        }
    }
    return names;
}

const FragmentOwners::Owner* FragmentOwners::Find(std::type_index fragment) const
{
    for (const Owner& owner : m_owners)
    {
        if (std::ranges::any_of(owner.fragments,
                                [fragment](const OwnedFragment& owned) { return owned.type == fragment; }))
        {
            return &owner;
        }
    }
    return nullptr;
}

CleanupDomainMask SceneEcsRuntime::RegisterFragmentOwner(std::string name, std::vector<OwnedFragment> fragments)
{
    if (!IsProcessorRegistrationSafe() || !m_activeProcessorRegistrationScope.has_value())
    {
        return 0;
    }
    return m_fragmentOwners.Add(std::move(name), std::move(fragments), *m_activeProcessorRegistrationScope);
}

std::vector<ECS::EntityHandle> SceneEcsRuntime::GetEntitiesToRelease(CleanupDomainMask domain) const
{
    std::vector<ECS::EntityHandle> entities;
    for (const ECS::EntityHandle entity : m_cleanupRequiredEntities)
    {
        const auto* state = m_registry.TryGet<EntityLifecycleState>(entity);
        if (state != nullptr && state->phase == EntityLifecyclePhase::CleanupRequired &&
            (state->requiredCleanupDomains & ~state->acknowledgedCleanupDomains & domain) != 0)
        {
            entities.push_back(entity);
        }
    }
    return entities;
}

std::string SceneEcsRuntime::GetAwaitedFragmentOwners() const
{
    CleanupDomainMask awaited = 0;
    for (const ECS::EntityHandle entity : GetEntitiesToRelease(RVX_MODULE_CLEANUP_DOMAINS))
    {
        const auto& state = *m_registry.TryGet<EntityLifecycleState>(entity);
        awaited |= state.requiredCleanupDomains & ~state.acknowledgedCleanupDomains;
    }
    return m_fragmentOwners.GetNames(awaited);
}
} // namespace RVX::SceneECS
