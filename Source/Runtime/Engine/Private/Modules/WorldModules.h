#pragma once

/**
 * @file WorldModules.h
 * @brief The parts of the modules in one World.
 */

#include "ModuleHost.h"
#include "Scene/ECS/SceneEcsRuntime.h"

#include <memory>
#include <string>
#include <vector>

namespace RVX
{
    class WorldModules final
    {
    public:
        WorldModules() = default;
        ~WorldModules() { Clear(); }
        WorldModules(const WorldModules&) = delete;
        WorldModules& operator=(const WorldModules&) = delete;

        /**
         * @brief Build the part of every module and register its processors and its fragments.
         *
         * Needs an open processor registration scope. Removing that scope also removes the
         * processors and the ownership, so call Clear only after that.
         */
        [[nodiscard]] bool Create(const ModuleHost& host, SceneECS::SceneEcsRuntime& scene, std::string& outError);
        void Clear() noexcept;

    private:
        // In the order of the dependencies. Destroyed in reverse.
        std::vector<std::unique_ptr<IWorldModule>> m_modules;
    };
} // namespace RVX
