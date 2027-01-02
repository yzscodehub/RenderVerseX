#pragma once

/**
 * @file ModuleRegistry.h
 * @brief What a module tells the engine about itself, and how modules find each other.
 */

#include "RenderContracts/RenderFeatureFactory.h"
#include "Scene/ECS/FragmentOwners.h"

#include <typeindex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace RVX
{
    /** @brief Services that modules offer to each other and to the application. */
    class ModuleServices final
    {
    public:
        /** @brief Returns nothing if no module offers the service. */
        template<typename Interface>
        [[nodiscard]] Interface* Find() const
        {
            const auto found = m_services.find(typeid(Interface));
            return found != m_services.end() ? static_cast<Interface*>(found->second) : nullptr;
        }

        /** @brief Returns false if the service is already there. */
        [[nodiscard]] bool Add(std::type_index type, void* service) { return m_services.emplace(type, service).second; }
        void Clear() { m_services.clear(); }

    private:
        std::unordered_map<std::type_index, void*> m_services;
    };

    /** @brief Passed to one module, which lists everything the engine has to know. */
    class ModuleRegistry final
    {
    public:
        /** @brief Only this module reads these fragments. It is asked before an entity that has one goes. */
        template<SceneECS::ModuleFragment... Fragments>
        void Own()
        {
            (m_fragments.push_back(SceneECS::OwnedFragment::Of<Fragments>()), ...);
        }

        /** @brief Offer a service. It must stay valid until the module stops. */
        template<typename Interface>
        void Provide(Interface& service)
        {
            m_services.emplace_back(typeid(Interface), &service);
        }

        /**
         * @brief Draw with passes of its own. The factory runs on the render thread.
         *
         * The feature reads the values that the World part published, see RenderChannelSet.
         */
        void AddRenderFeature(RenderFeatureFactory factory) { m_renderFeatures.push_back(std::move(factory)); }

        [[nodiscard]] const std::vector<SceneECS::OwnedFragment>& GetFragments() const { return m_fragments; }
        [[nodiscard]] const std::vector<std::pair<std::type_index, void*>>& GetServices() const { return m_services; }
        [[nodiscard]] const std::vector<RenderFeatureFactory>& GetRenderFeatures() const { return m_renderFeatures; }

    private:
        std::vector<SceneECS::OwnedFragment> m_fragments;
        std::vector<std::pair<std::type_index, void*>> m_services;
        std::vector<RenderFeatureFactory> m_renderFeatures;
    };
} // namespace RVX
