#include "Render/Pipelines/MaterialPipelineLayout.h"

#include "Core/Log.h"
#include "Render/Material/MaterialGPUData.h"
#include "Render/Pipelines/RenderShaderProgramLoader.h"
#include "ShaderContracts/ShaderLayout.h"

#include <algorithm>
#include <utility>

namespace RVX
{
namespace
{
    bool IsRequiredDefaultLitBinding(uint32 set, uint32 binding)
    {
        if (set == 0 &&
            binding <= MaterialPipelineLayout::DefaultLitTransmissionDepthPyramidBinding)
        {
            return true;
        }

        if (set == 1 && binding <= 3)
        {
            return true;
        }

        return set == 2 &&
            binding <= 1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT * 2;
    }

    bool BindingTypeMatches(RHIBindingType actual, RHIBindingType expected)
    {
        if (actual == expected)
        {
            return true;
        }

        return expected == RHIBindingType::DynamicUniformBuffer &&
               actual == RHIBindingType::UniformBuffer;
    }

    void BuildDefaultLitContractLayouts(
        std::vector<RHIDescriptorSetLayoutDesc>& outLayouts,
        bool useDX11CompactMaterialSamplers)
    {
        outLayouts.clear();
        outLayouts.resize(3);

        auto& frameLayout = outLayouts[0];
        frameLayout.debugName = "DefaultFrameSetLayout";
        frameLayout.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Vertex | RHIShaderStage::Pixel);
        frameLayout.AddBinding(1, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
        frameLayout.AddBinding(2, RHIBindingType::Sampler, RHIShaderStage::Pixel);
        frameLayout.AddBinding(3, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
        frameLayout.AddBinding(4, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
        frameLayout.AddBinding(5, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
        frameLayout.AddBinding(6, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
        frameLayout.AddBinding(7, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
        frameLayout.AddBinding(8, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
        frameLayout.AddBinding(9, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
        frameLayout.AddBinding(10, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
        frameLayout.AddBinding(11, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
        frameLayout.AddBinding(12, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
        frameLayout.AddBinding(13, RHIBindingType::Sampler, RHIShaderStage::Pixel);
        frameLayout.AddBinding(MaterialPipelineLayout::DefaultLitExposureStateBinding,
                               RHIBindingType::ShaderResourceBuffer,
                               RHIShaderStage::Pixel);
        frameLayout.AddBinding(MaterialPipelineLayout::DefaultLitAmbientOcclusionBinding,
                               RHIBindingType::SampledTexture,
                               RHIShaderStage::Pixel);
        frameLayout.AddBinding(MaterialPipelineLayout::DefaultLitOpaqueSceneColorPyramidBinding,
                               RHIBindingType::SampledTexture,
                               RHIShaderStage::Pixel);
        frameLayout.AddBinding(MaterialPipelineLayout::DefaultLitLocalShadowAtlasBinding,
                               RHIBindingType::SampledTexture,
                               RHIShaderStage::Pixel);
        frameLayout.AddBinding(
            MaterialPipelineLayout::DefaultLitFroxelVolumetricLightingBinding,
            RHIBindingType::SampledTexture,
            RHIShaderStage::Pixel);
        frameLayout.AddBinding(
            MaterialPipelineLayout::DefaultLitTransmissionDepthPyramidBinding,
            RHIBindingType::SampledTexture,
            RHIShaderStage::Pixel);

        auto& objectLayout = outLayouts[1];
        objectLayout.debugName = "DefaultObjectSetLayout";
        objectLayout.AddDynamicBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Vertex);
        objectLayout.AddBinding(1, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex);
        objectLayout.AddBinding(2, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex);
        objectLayout.AddBinding(3, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex);

        auto& materialLayout = outLayouts[2];
        materialLayout.debugName = "DefaultMaterialSetLayout";
        materialLayout.AddDynamicBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
        for (uint32 slot = 0; slot < RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT; ++slot)
        {
            materialLayout.AddBinding(1 + slot, RHIBindingType::SampledTexture,
                                      RHIShaderStage::Pixel);
        }
        const uint32 materialSamplerSlotCount =
            useDX11CompactMaterialSamplers ? 8u
                                           : RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
        for (uint32 slot = 0; slot < materialSamplerSlotCount; ++slot)
        {
            materialLayout.AddBinding(1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT + slot,
                                      RHIBindingType::Sampler,
                                      RHIShaderStage::Pixel);
        }
        materialLayout.AddBinding(1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT * 2,
                                  RHIBindingType::ShaderResourceBuffer,
                                  RHIShaderStage::Pixel);
    }
}

bool MaterialPipelineLayout::Initialize(
    IRHIDevice& device, const ShaderProgramMetadata* vertex,
    const ShaderProgramMetadata* pixel, std::string& error)
{
    std::vector<RHIDescriptorSetLayoutDesc> layoutDescs;
    if (!BuildReflectedDefaultLitLayouts(
            device.GetBackendType(), vertex, pixel, layoutDescs, error))
    {
        return false;
    }

    m_setLayouts.resize(3);
    m_setLayouts[0] = device.CreateDescriptorSetLayout(layoutDescs[0]);
    m_setLayouts[1] = device.CreateDescriptorSetLayout(layoutDescs[1]);
    m_setLayouts[2] = device.CreateDescriptorSetLayout(layoutDescs[2]);

    if (!m_setLayouts[0] || !m_setLayouts[1] || !m_setLayouts[2])
    {
        error = "Failed to create descriptor set layouts";
        return false;
    }

    RHIPipelineLayoutDesc layoutDesc;
    layoutDesc.debugName = "DefaultLitPipelineLayout";
    layoutDesc.setLayouts.push_back(m_setLayouts[0].Get());
    layoutDesc.setLayouts.push_back(m_setLayouts[1].Get());
    layoutDesc.setLayouts.push_back(m_setLayouts[2].Get());

    m_pipelineLayout = device.CreatePipelineLayout(layoutDesc);
    if (!m_pipelineLayout)
    {
        error = "Failed to create pipeline layout";
        return false;
    }

    RVX_CORE_DEBUG("PipelineCache: Created pipeline layout with {} set layouts", m_setLayouts.size());
    return true;
}

void MaterialPipelineLayout::Reset() noexcept
{
    m_pipelineLayout.Reset();
    m_setLayouts.clear();
}

bool MaterialPipelineLayout::BuildReflectedDefaultLitLayouts(
    RHIBackendType backend, const ShaderProgramMetadata* vertex,
    const ShaderProgramMetadata* pixel,
    std::vector<RHIDescriptorSetLayoutDesc>& outLayouts, std::string& error)
{
    outLayouts.clear();

    if (!vertex || !pixel)
    {
        error = "Shader compile results are missing";
        return false;
    }

    if (backend == RHIBackendType::DX11)
    {
        // DX11 shader reflection does not reliably preserve HLSL register spaces.
        // DefaultLit has a stable public set0/set1/set2 contract, so keep that
        // contract explicit instead of trusting a lossy reflection remap.
        BuildDefaultLitContractLayouts(outLayouts, true);
        return ValidateDefaultLitLayouts(backend, outLayouts, error);
    }

    if (vertex->reflection.resources.empty() &&
        pixel->reflection.resources.empty())
    {
        error = "Shader reflection metadata is missing";
        return false;
    }

    AutoPipelineLayout autoLayout = BuildAutoPipelineLayout({
        {vertex->reflection, RHIShaderStage::Vertex},
        {pixel->reflection, RHIShaderStage::Pixel}
    });

    if (autoLayout.setLayouts.size() < 3)
    {
        error = "DefaultLit reflection did not produce the required three descriptor sets";
        return false;
    }

    outLayouts = std::move(autoLayout.setLayouts);
    outLayouts.resize(3);
    outLayouts[0].debugName = "DefaultFrameSetLayout";
    outLayouts[1].debugName = "DefaultObjectSetLayout";
    outLayouts[2].debugName = "DefaultMaterialSetLayout";

    auto ensureBinding = [](RHIDescriptorSetLayoutDesc& layout,
                            uint32 binding,
                            RHIBindingType type,
                            RHIShaderStage visibility)
    {
        auto it = std::find_if(layout.entries.begin(), layout.entries.end(),
            [binding](const RHIBindingLayoutEntry& entry)
            {
                return entry.binding == binding;
            });

        if (it == layout.entries.end())
        {
            layout.entries.push_back({binding, type, visibility, 1, false});
            return;
        }

        it->type = type;
        it->visibility = it->visibility | visibility;
        it->count = 1;
        it->isDynamic = false;
    };

    ensureBinding(outLayouts[0], 3, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
    ensureBinding(outLayouts[0], 4, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
    ensureBinding(outLayouts[0], 5, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
    ensureBinding(outLayouts[0], 6, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
    ensureBinding(outLayouts[0], 7, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
    ensureBinding(outLayouts[0], 8, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
    ensureBinding(outLayouts[0], 9, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
    ensureBinding(outLayouts[0], MaterialPipelineLayout::DefaultLitExposureStateBinding,
                  RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
    ensureBinding(outLayouts[0], MaterialPipelineLayout::DefaultLitAmbientOcclusionBinding,
                  RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
    ensureBinding(outLayouts[0], MaterialPipelineLayout::DefaultLitOpaqueSceneColorPyramidBinding,
                  RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
    ensureBinding(outLayouts[0], MaterialPipelineLayout::DefaultLitLocalShadowAtlasBinding,
                  RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
    ensureBinding(outLayouts[0],
                  MaterialPipelineLayout::DefaultLitFroxelVolumetricLightingBinding,
                  RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
    ensureBinding(outLayouts[0],
                  MaterialPipelineLayout::DefaultLitTransmissionDepthPyramidBinding,
                  RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
    ensureBinding(outLayouts[1], 1, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex);
    ensureBinding(outLayouts[1], 2, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex);
    ensureBinding(outLayouts[1], 3, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex);
    for (uint32 binding = 1;
         binding <= RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
         ++binding)
    {
        ensureBinding(outLayouts[2], binding, RHIBindingType::SampledTexture,
                      RHIShaderStage::Pixel);
    }
    const uint32 materialSamplerSlotCount =
        (backend == RHIBackendType::DX11 || backend == RHIBackendType::Metal)
            ? 8u
            : RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
    for (uint32 binding = 1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
         binding < 1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT +
                 materialSamplerSlotCount;
         ++binding)
    {
        ensureBinding(outLayouts[2], binding, RHIBindingType::Sampler,
                      RHIShaderStage::Pixel);
    }
    ensureBinding(outLayouts[2], 1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT * 2,
                  RHIBindingType::ShaderResourceBuffer,
                  RHIShaderStage::Pixel);

    for (uint32 setIndex = 0; setIndex < static_cast<uint32>(outLayouts.size()); ++setIndex)
    {
        auto& entries = outLayouts[setIndex].entries;
        for (auto& entry : entries)
        {
            if ((setIndex == 1 || setIndex == 2) &&
                entry.binding == 0 &&
                entry.type == RHIBindingType::UniformBuffer)
            {
                entry.type = RHIBindingType::DynamicUniformBuffer;
                entry.isDynamic = true;
            }

            if (!IsRequiredDefaultLitBinding(setIndex, entry.binding))
            {
                RVX_CORE_WARN("PipelineCache: DefaultLit reflection includes optional set {} binding {}; leaving it in the layout",
                              setIndex,
                              entry.binding);
            }
        }

        std::sort(entries.begin(), entries.end(),
            [](const RHIBindingLayoutEntry& a, const RHIBindingLayoutEntry& b)
            {
                if (a.binding != b.binding)
                    return a.binding < b.binding;
                return static_cast<uint8>(a.type) < static_cast<uint8>(b.type);
            });
    }

    return ValidateDefaultLitLayouts(backend, outLayouts, error);
}

bool MaterialPipelineLayout::ValidateDefaultLitLayouts(
    RHIBackendType backend, const std::vector<RHIDescriptorSetLayoutDesc>& layouts,
    std::string& error)
{
    if (layouts.size() < 3)
    {
        error = "DefaultLit layout validation requires three descriptor sets";
        return false;
    }

    auto requireBinding = [&layouts, &error](uint32 set, uint32 binding, RHIBindingType expectedType) -> bool
    {
        const auto& entries = layouts[set].entries;
        auto it = std::find_if(entries.begin(), entries.end(),
            [binding](const RHIBindingLayoutEntry& entry)
            {
                return entry.binding == binding;
            });

        if (it == entries.end())
        {
            error = "DefaultLit reflection missing required set " +
                         std::to_string(set) + " binding " + std::to_string(binding);
            return false;
        }

        if (!BindingTypeMatches(it->type, expectedType))
        {
            error = "DefaultLit reflection incompatible type at set " +
                         std::to_string(set) + " binding " + std::to_string(binding);
            return false;
        }

        if (expectedType == RHIBindingType::DynamicUniformBuffer && !it->isDynamic)
        {
            error = "DefaultLit dynamic binding is not marked dynamic at set " +
                         std::to_string(set) + " binding " + std::to_string(binding);
            return false;
        }

        return true;
    };

    if (!requireBinding(0, 0, RHIBindingType::UniformBuffer))
        return false;
    if (!requireBinding(0, 1, RHIBindingType::SampledTexture))
        return false;
    if (!requireBinding(0, 2, RHIBindingType::Sampler))
        return false;
    if (!requireBinding(0, 3, RHIBindingType::UniformBuffer))
        return false;
    if (!requireBinding(0, 4, RHIBindingType::ShaderResourceBuffer))
        return false;
    if (!requireBinding(0, 5, RHIBindingType::ShaderResourceBuffer))
        return false;
    if (!requireBinding(0, 6, RHIBindingType::SampledTexture))
        return false;
    if (!requireBinding(0, 7, RHIBindingType::UniformBuffer))
        return false;
    if (!requireBinding(0, 8, RHIBindingType::ShaderResourceBuffer))
        return false;
    if (!requireBinding(0, 9, RHIBindingType::ShaderResourceBuffer))
        return false;
    for (uint32 binding = 10; binding <= 12; ++binding)
    {
        if (!requireBinding(0, binding, RHIBindingType::SampledTexture))
            return false;
    }
    if (!requireBinding(0, 13, RHIBindingType::Sampler))
        return false;
    if (!requireBinding(0, MaterialPipelineLayout::DefaultLitExposureStateBinding,
                        RHIBindingType::ShaderResourceBuffer))
        return false;
    if (!requireBinding(0, MaterialPipelineLayout::DefaultLitAmbientOcclusionBinding,
                        RHIBindingType::SampledTexture))
        return false;
    if (!requireBinding(0, MaterialPipelineLayout::DefaultLitOpaqueSceneColorPyramidBinding,
                        RHIBindingType::SampledTexture))
        return false;
    if (!requireBinding(0, MaterialPipelineLayout::DefaultLitLocalShadowAtlasBinding,
                        RHIBindingType::SampledTexture))
        return false;
    if (!requireBinding(0,
                        MaterialPipelineLayout::DefaultLitFroxelVolumetricLightingBinding,
                        RHIBindingType::SampledTexture))
        return false;
    if (!requireBinding(0,
                        MaterialPipelineLayout::DefaultLitTransmissionDepthPyramidBinding,
                        RHIBindingType::SampledTexture))
        return false;
    if (!requireBinding(1, 0, RHIBindingType::DynamicUniformBuffer))
        return false;
    if (!requireBinding(1, 1, RHIBindingType::ShaderResourceBuffer))
        return false;
    if (!requireBinding(1, 2, RHIBindingType::ShaderResourceBuffer))
        return false;
    if (!requireBinding(1, 3, RHIBindingType::ShaderResourceBuffer))
        return false;
    if (!requireBinding(2, 0, RHIBindingType::DynamicUniformBuffer))
        return false;

    for (uint32 binding = 1;
         binding <= RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
         ++binding)
    {
        if (!requireBinding(2, binding, RHIBindingType::SampledTexture))
            return false;
    }

    const uint32 materialSamplerSlotCount =
        (backend == RHIBackendType::DX11 || backend == RHIBackendType::Metal)
            ? 8u
            : RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
    for (uint32 binding = 1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
         binding < 1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT +
                 materialSamplerSlotCount;
         ++binding)
    {
        if (!requireBinding(2, binding, RHIBindingType::Sampler))
            return false;
    }

    if (!requireBinding(2, 1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT * 2,
                        RHIBindingType::ShaderResourceBuffer))
        return false;

    const bool compactMaterialSamplers = backend == RHIBackendType::DX11 || backend == RHIBackendType::Metal;
    if (compactMaterialSamplers)
    {
        for (const RHIBindingLayoutEntry& entry : layouts[2].entries)
        {
            if (entry.type != RHIBindingType::Sampler)
            {
                continue;
            }
            if (entry.binding < 1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT ||
                entry.binding >= 1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT +
                    materialSamplerSlotCount)
            {
                error = "Compact material sampler ABI contains an unsupported set 2 sampler binding " +
                    std::to_string(entry.binding);
                return false;
            }
        }
    }

    return true;
}
} // namespace RVX
