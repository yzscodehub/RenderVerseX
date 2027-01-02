#pragma once

/**
 * @file ModuleHost.h
 * @brief Owns the modules of an engine and runs them in the order of their dependencies.
 */

#include "ModuleApi/IModule.h"

#include <memory>
#include <span>
#include <string>
#include <vector>

namespace RVX
{
    class ModuleHost final
    {
    public:
        struct Entry
        {
            std::unique_ptr<IModule> module;
            ModuleInfo info;
            ModuleRegistry registry;
        };

        ModuleHost() = default;
        ~ModuleHost() { Stop(); }
        ModuleHost(const ModuleHost&) = delete;
        ModuleHost& operator=(const ModuleHost&) = delete;

        /** @brief Returns false once the modules are registered. */
        [[nodiscard]] bool Add(std::unique_ptr<IModule> module);
        /** @brief Check the dependencies, sort the modules and let each list what it has. */
        [[nodiscard]] bool Register(std::string& outError);
        /** @brief Start every module. If one fails, stop the ones that already run. */
        [[nodiscard]] bool Start(std::string& outError);
        void Stop() noexcept;

        /** @brief In the order in which they start. */
        [[nodiscard]] std::span<const Entry> GetModules() const { return m_modules; }
        [[nodiscard]] const ModuleServices& GetServices() const { return m_services; }

    private:
        [[nodiscard]] bool Sort(std::string& outError);

        std::vector<Entry> m_modules;
        ModuleServices m_services;
        size_t m_startedCount = 0;
        bool m_registered = false;
    };
} // namespace RVX
