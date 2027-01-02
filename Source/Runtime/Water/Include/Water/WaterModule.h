#pragma once

/**
 * @file WaterModule.h
 * @brief Draws every WaterSurface and every River. Add the module to the engine to use it.
 */

#include "ModuleApi/IModule.h"

namespace RVX::Water
{
    class WaterModule final : public IModule
    {
    public:
        [[nodiscard]] ModuleInfo GetInfo() const override { return {.name = "Water"}; }
        void Register(ModuleRegistry& registry) override;
        [[nodiscard]] std::unique_ptr<IWorldModule> CreateWorldModule(const WorldModuleContext& world) override;
    };
} // namespace RVX::Water
