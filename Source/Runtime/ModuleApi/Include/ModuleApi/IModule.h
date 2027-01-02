#pragma once

/**
 * @file IModule.h
 * @brief How an optional module joins the engine. See Docs/architecture/modules.md.
 */

#include "ECS/Entity.h"
#include "ModuleApi/ModuleRegistry.h"
#include "ModuleApi/ProcessorRegistrar.h"

#include <memory>
#include <span>
#include <string>
#include <vector>

namespace RVX::SceneECS
{
    class SceneEcsRuntime;
}

namespace RVX
{
    struct ModuleInfo
    {
        /** Unique. Also the prefix of the processors of the module. */
        std::string name;
        /** The engine does not start without these modules. */
        std::vector<std::string> required;
        /** These modules start first if the application adds them. */
        std::vector<std::string> optional;
    };

    /** @brief Collects what a module has released. Everything else is asked for again in the next frame. */
    class ReleaseReceipt final
    {
    public:
        void Confirm(ECS::EntityHandle entity) { m_confirmed.push_back(entity); }
        [[nodiscard]] std::span<const ECS::EntityHandle> GetConfirmed() const { return m_confirmed; }

    private:
        std::vector<ECS::EntityHandle> m_confirmed;
    };

    /** @brief The part of a module that exists once in every World. */
    class IWorldModule
    {
    public:
        virtual ~IWorldModule() = default;

        virtual void RegisterProcessors(ProcessorRegistrar& processors) = 0;
        /**
         * @brief These entities are about to go, free what belongs to them.
         *
         * Called at the end of a frame until every entity is confirmed. Also confirm
         * the entities for which there is nothing to free.
         */
        virtual void Release(std::span<const ECS::EntityHandle> entities, ReleaseReceipt& receipt) = 0;
    };

    /** @brief What a module gets to build its part of a World. All of it outlives that part. */
    struct WorldModuleContext
    {
        SceneECS::SceneEcsRuntime& scene;
        const ModuleServices& services;
    };

    /** @brief An optional module. It lives as long as the engine. Every call is on the main thread. */
    class IModule
    {
    public:
        virtual ~IModule() = default;

        [[nodiscard]] virtual ModuleInfo GetInfo() const = 0;
        /** @brief Only say what the module has. Other modules may not be registered yet. */
        virtual void Register(ModuleRegistry& registry) = 0;
        /** @brief Called in the order of the dependencies, when all modules are registered. */
        [[nodiscard]] virtual bool Start(const ModuleServices& services)
        {
            static_cast<void>(services);
            return true;
        }
        /** @brief Called in the reverse order, when all Worlds are gone. */
        virtual void Stop() {}
        /** @brief Return nothing if the module has no part in a World. */
        [[nodiscard]] virtual std::unique_ptr<IWorldModule> CreateWorldModule(const WorldModuleContext& world)
        {
            static_cast<void>(world);
            return nullptr;
        }
    };
} // namespace RVX
