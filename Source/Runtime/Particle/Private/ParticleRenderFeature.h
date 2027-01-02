#pragma once

/**
 * @file ParticleRenderFeature.h
 * @brief The render thread's part of the particles.
 */

#include "ParticleSimulation.h"
#include "Render/Features/IRenderFeature.h"
#include "Render/Features/RenderFeatureServices.h"

#include <memory>
#include <vector>

namespace RVX::Particle
{
    /** @brief What the renderer gets for an emitter in one frame. */
    struct ParticleRenderItem
    {
        float32 detail = 0.0f;
        float32 softness = 0.0f;
        /** Never empty. */
        std::shared_ptr<const std::vector<ParticleInstance>> particles;
    };

    [[nodiscard]] std::unique_ptr<IRenderFeature> CreateParticleRenderFeature(const RenderFeatureServices& services);
} // namespace RVX::Particle
