#pragma once

/**
 * @file FragmentOwners.h
 * @brief Which module owns which fragments, known only at run time.
 */

#include "ECS/Registry.h"
#include "Scene/ECS/Fragments.h"

#include <string>
#include <string_view>
#include <typeindex>
#include <vector>

namespace RVX::SceneECS
{
    /** @brief Cleanup domains that modules get at run time, one each. The fixed ones are below. */
    inline constexpr CleanupDomainMask RVX_MODULE_CLEANUP_DOMAINS = 0x7fff0000u;
    static_assert((RVX_MODULE_CLEANUP_DOMAINS & ToCleanupDomainMask(CleanupDomain::All)) == 0);

    /**
     * @brief A fragment that means nothing without the module that reads it.
     *
     * Declare `static constexpr bool needsModule = true;` in the fragment. A World without the
     * module then rejects the fragment right away, instead of waiting for an owner that never answers.
     */
    template<typename T>
    concept ModuleFragment = ECS::Fragment<T> && requires { requires T::needsModule; };

    /** @brief A fragment type without its C++ type. */
    struct OwnedFragment
    {
        std::type_index type;
        bool (*isOn)(const ECS::Registry& registry, ECS::EntityHandle entity);

        template<ModuleFragment T>
        [[nodiscard]] static OwnedFragment Of()
        {
            return {typeid(T), [](const ECS::Registry& registry, ECS::EntityHandle entity)
                    { return registry.TryGet<T>(entity) != nullptr; }};
        }
    };

    /** @brief The owners in one Scene. Each has one cleanup domain. */
    class FragmentOwners final
    {
    public:
        /** @brief Returns the domain of the new owner, or 0 if a fragment has an owner or no domain is left. */
        [[nodiscard]] CleanupDomainMask Add(std::string name, std::vector<OwnedFragment> fragments, uint64 scopeId);
        void RemoveScope(uint64 scopeId);
        void Clear() { m_owners.clear(); }

        /** @brief Reports an error if no module owns the fragment. */
        [[nodiscard]] bool Accepts(std::type_index fragment) const;
        /** @brief The owners that must release something before the entity can go. */
        [[nodiscard]] CleanupDomainMask FindDomains(const ECS::Registry& registry, ECS::EntityHandle entity) const;
        /** @brief Names for a message, separated by commas. */
        [[nodiscard]] std::string GetNames(CleanupDomainMask domains) const;

    private:
        struct Owner
        {
            std::string name;
            CleanupDomainMask domain = 0;
            std::vector<OwnedFragment> fragments;
            uint64 scopeId = 0;
        };

        [[nodiscard]] const Owner* Find(std::type_index fragment) const;

        std::vector<Owner> m_owners;
    };
} // namespace RVX::SceneECS
