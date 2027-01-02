#include "Render/Pipelines/GraphicsPipelineStateHash.h"
#include "Render/Pipelines/RenderShaderProgramLoader.h"

#include <cstring>

namespace RVX
{
namespace
{
    constexpr uint64 RVX_PIPELINE_HASH_OFFSET_BASIS = 0xcbf29ce484222325ull;
    constexpr uint64 RVX_PIPELINE_HASH_PRIME = 0x100000001b3ull;
    void HashBytes(uint64& hash, const void* data, size_t size)
    {
        const auto* bytes = static_cast<const uint8*>(data);
        for (size_t i = 0; i < size; ++i)
        {
            hash ^= bytes[i];
            hash *= RVX_PIPELINE_HASH_PRIME;
        }
    }

    template<typename T>
    void HashValue(uint64& hash, const T& value)
    {
        HashBytes(hash, &value, sizeof(T));
    }

    void HashString(uint64& hash, const char* value)
    {
        if (!value)
        {
            uint32 zeroLength = 0;
            HashValue(hash, zeroLength);
            return;
        }

        uint32 length = static_cast<uint32>(std::strlen(value));
        HashValue(hash, length);
        HashBytes(hash, value, length);
    }

    void HashFloat(uint64& hash, float value)
    {
        if (value == 0.0f)
        {
            value = 0.0f;
        }

        uint32 bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        HashValue(hash, bits);
    }

}

uint64 ComputeShaderProgramHash(const ShaderProgramMetadata* metadata) noexcept
{
    uint64 hash = RVX_PIPELINE_HASH_OFFSET_BASIS;
    if (metadata != nullptr) HashValue(hash, metadata->contentHash);
    return hash;
}

uint64 ComputeGraphicsPipelineStateHash(
    const RHIGraphicsPipelineDesc& desc, RHIBackendType backend,
    MaterialPipelineVariant variant, uint32 purposeSalt,
    const GraphicsPipelineShaderIdentity& shaderIdentity,
    std::span<const GraphicsPipelineLayoutHashExtension> layoutExtensions)
{
    uint64 hash = RVX_PIPELINE_HASH_OFFSET_BASIS;
    HashValue(hash, backend);
    HashValue(hash, variant);
    HashValue(hash, purposeSalt);
    HashValue(hash, shaderIdentity.vertexProgramHash);
    HashValue(hash, shaderIdentity.pixelProgramHash);
    HashValue(
        hash,
        desc.vertexShader
            ? desc.vertexShader->GetInterface().hash
            : 0ull);
    HashValue(
        hash,
        desc.pixelShader
            ? desc.pixelShader->GetInterface().hash
            : 0ull);
    HashValue(
        hash,
        desc.geometryShader
            ? desc.geometryShader->GetInterface().hash
            : 0ull);
    HashValue(
        hash,
        desc.hullShader
            ? desc.hullShader->GetInterface().hash
            : 0ull);
    HashValue(
        hash,
        desc.domainShader
            ? desc.domainShader->GetInterface().hash
            : 0ull);

    for (const GraphicsPipelineLayoutHashExtension& extension : layoutExtensions)
    {
        if (extension.includePushConstants)
        {
            HashValue(hash, extension.pushConstantSize);
            HashValue(hash, extension.pushConstantStages);
        }
        HashValue(hash, static_cast<uint32>(extension.entries.size()));
        for (const RHIBindingLayoutEntry& entry : extension.entries)
        {
            HashValue(hash, entry.binding);
            HashValue(hash, entry.type);
            HashValue(hash, entry.visibility);
            HashValue(hash, entry.count);
            HashValue(hash, entry.isDynamic);
            if (extension.includeResourceDataVolatility)
                HashValue(hash, entry.resourceDataVolatility);
        }
    }

    HashValue(hash, desc.tessellationControlPoints);
    HashValue(hash, desc.primitiveTopology);
    HashValue(hash, desc.numRenderTargets);
    for (uint32 i = 0; i < RVX_MAX_RENDER_TARGETS; ++i)
    {
        HashValue(hash, desc.renderTargetFormats[i]);
    }
    HashValue(hash, desc.depthStencilFormat);
    HashValue(hash, desc.sampleCount);

    HashValue(hash, desc.rasterizerState.fillMode);
    HashValue(hash, desc.rasterizerState.cullMode);
    HashValue(hash, desc.rasterizerState.frontFace);
    HashFloat(hash, desc.rasterizerState.depthBias);
    HashFloat(hash, desc.rasterizerState.depthBiasClamp);
    HashFloat(hash, desc.rasterizerState.slopeScaledDepthBias);
    HashValue(hash, desc.rasterizerState.depthClipEnable);
    HashValue(hash, desc.rasterizerState.multisampleEnable);
    HashValue(hash, desc.rasterizerState.antialiasedLineEnable);
    HashValue(hash, desc.rasterizerState.conservativeRasterEnable);

    HashValue(hash, desc.depthStencilState.depthTestEnable);
    HashValue(hash, desc.depthStencilState.depthWriteEnable);
    HashValue(hash, desc.depthStencilState.depthCompareOp);
    HashValue(hash, desc.depthStencilState.stencilTestEnable);
    HashValue(hash, desc.depthStencilState.stencilReadMask);
    HashValue(hash, desc.depthStencilState.stencilWriteMask);
    HashValue(hash, desc.depthStencilState.frontFace.failOp);
    HashValue(hash, desc.depthStencilState.frontFace.depthFailOp);
    HashValue(hash, desc.depthStencilState.frontFace.passOp);
    HashValue(hash, desc.depthStencilState.frontFace.compareOp);
    HashValue(hash, desc.depthStencilState.backFace.failOp);
    HashValue(hash, desc.depthStencilState.backFace.depthFailOp);
    HashValue(hash, desc.depthStencilState.backFace.passOp);
    HashValue(hash, desc.depthStencilState.backFace.compareOp);

    HashValue(hash, desc.blendState.alphaToCoverageEnable);
    HashValue(hash, desc.blendState.independentBlendEnable);
    for (const auto& target : desc.blendState.renderTargets)
    {
        HashValue(hash, target.blendEnable);
        HashValue(hash, target.srcColorBlend);
        HashValue(hash, target.dstColorBlend);
        HashValue(hash, target.colorBlendOp);
        HashValue(hash, target.srcAlphaBlend);
        HashValue(hash, target.dstAlphaBlend);
        HashValue(hash, target.alphaBlendOp);
        HashValue(hash, target.colorWriteMask);
    }

    const uint32 inputElementCount = static_cast<uint32>(desc.inputLayout.elements.size());
    HashValue(hash, inputElementCount);
    for (const auto& element : desc.inputLayout.elements)
    {
        HashString(hash, element.semanticName);
        HashValue(hash, element.semanticIndex);
        HashValue(hash, element.location);
        HashValue(hash, element.format);
        HashValue(hash, element.inputSlot);
        HashValue(hash, element.alignedByteOffset);
        HashValue(hash, element.perInstance);
        HashValue(hash, element.instanceDataStepRate);
    }

    return hash;
}
} // namespace RVX
