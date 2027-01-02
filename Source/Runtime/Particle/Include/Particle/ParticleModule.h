#pragma once

/**
 * @file ParticleModule.h
 * @brief Simulates and draws every ParticleEmitter. Add the module to the engine to use it.
 */

#include "ModuleApi/IModule.h"

namespace RVX::Particle
{
    class ParticleModule final : public IModule
    {
    public:
        [[nodiscard]] ModuleInfo GetInfo() const override { return {.name = "Particle"}; }
        void Register(ModuleRegistry& registry) override;
        [[nodiscard]] std::unique_ptr<IWorldModule> CreateWorldModule(const WorldModuleContext& world) override;
    };
} // namespace RVX::Particle
