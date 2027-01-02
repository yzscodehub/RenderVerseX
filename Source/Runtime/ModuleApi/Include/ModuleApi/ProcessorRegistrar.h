#pragma once

/**
 * @file ProcessorRegistrar.h
 * @brief Collects the processors of one module.
 */

#include "ECS/ProcessorScheduler.h"

#include <string>
#include <utility>
#include <vector>

namespace RVX
{
    /**
     * @brief Keeps the processors of a module apart from those of other modules.
     *
     * A module orders its work by phase. `order`, `before` and `after` only reach its own
     * processors. Within a phase, a module runs after the modules it depends on.
     */
    class ProcessorRegistrar final
    {
    public:
        ProcessorRegistrar(std::string module, uint32 position) : m_module(std::move(module)), m_position(position) {}

        void Add(ECS::ProcessorDescriptor descriptor);
        [[nodiscard]] std::vector<ECS::ProcessorDescriptor> TakeAll() { return std::exchange(m_descriptors, {}); }

    private:
        std::string m_module;
        uint32 m_position = 0;
        std::vector<ECS::ProcessorDescriptor> m_descriptors;
    };
} // namespace RVX
