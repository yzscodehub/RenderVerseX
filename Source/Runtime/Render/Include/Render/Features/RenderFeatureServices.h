#pragma once

/**
 * @file RenderFeatureServices.h
 * @brief What a render feature of a module gets when it is created.
 */

#include "Render/Features/RenderFeatureTypes.h"
#include "RenderContracts/RenderFeatureFactory.h"

namespace RVX
{
    class IRHIDevice;
    class IShaderProgramProvider;
    class PipelineCache;

    /** @brief The references stay valid as long as the feature. */
    struct RenderFeatureServices
    {
        /** The identity that the feature has to return from Describe. */
        RenderFeatureId id{};
        IRHIDevice& device;
        IShaderProgramProvider& shaderPrograms;
        PipelineCache& pipelineCache;
        /** Near is 1 and far is 0. */
        bool reverseZ = false;
    };
} // namespace RVX
