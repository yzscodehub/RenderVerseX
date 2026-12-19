#pragma once

#include "Render/Material/MaterialClassification.h"
#include "RHI/RHI.h"

#include <span>

namespace RVX
{
    struct ShaderProgramMetadata;
    struct GraphicsPipelineShaderIdentity
    {
        uint64 vertexProgramHash = 0xcbf29ce484222325ull;
        uint64 pixelProgramHash = 0xcbf29ce484222325ull;
    };
    /** Optional layout ABI bytes appended in the existing stable hash order. */
    struct GraphicsPipelineLayoutHashExtension
    {
        std::span<const RHIBindingLayoutEntry> entries{};
        bool includePushConstants = false;
        uint32 pushConstantSize = 0;
        uint32 pushConstantStages = 0;
        bool includeResourceDataVolatility = false;
    };
    [[nodiscard]] uint64 ComputeShaderProgramHash(
        const ShaderProgramMetadata* metadata) noexcept;
    [[nodiscard]] uint64 ComputeGraphicsPipelineStateHash(
        const RHIGraphicsPipelineDesc& desc, RHIBackendType backend,
        MaterialPipelineVariant variant, uint32 purposeSalt,
        const GraphicsPipelineShaderIdentity& shaderIdentity,
        std::span<const GraphicsPipelineLayoutHashExtension> layoutExtensions = {});
} // namespace RVX
