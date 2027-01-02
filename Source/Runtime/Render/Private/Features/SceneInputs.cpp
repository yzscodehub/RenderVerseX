#include "Render/Features/SceneInputs.h"

#include "Render/PipelineCache.h"
#include "Render/Renderer/ViewData.h"

namespace RVX
{
void SceneInputs::Declare(RenderGraphBuilder& builder, const PreTranslucencyOutputs& scene,
                          const SceneDepthSnapshot& depthSnapshot, const ViewData& view)
{
    const auto read = [&builder](RGTextureHandle texture, RHIFormat format, RHITextureDimension dimension)
    {
        RHITextureViewDesc desc{.format = format, .dimension = dimension, .type = RHITextureViewType::ShaderResource};
        if (format == RHIFormat::D32_FLOAT)
        {
            desc.subresourceRange.aspect = RHITextureAspect::Depth;
        }
        return builder.Read(builder.CreateTextureView(texture, desc),
                            MakeRGAccessDesc(RHIResourceState::ShaderResource, RHIShaderStage::Pixel));
    };
    m_color = read(scene.opaqueSceneColorPyramid.texture, RHIFormat::RGBA16_FLOAT, RHITextureDimension::Texture2D);
    m_depth = read(depthSnapshot.depthSnapshot, RHIFormat::D32_FLOAT, RHITextureDimension::Texture2D);
    if (!scene.volumetricIdentityRoute)
    {
        m_volumetricLighting =
            read(scene.integratedScatteringTransmittance, RHIFormat::RGBA16_FLOAT, RHITextureDimension::Texture3D);
    }
    if (GetEnvironmentIntensity(view) > 0.0f)
    {
        const RHITextureDesc* desc = builder.GetTextureDesc(view.environmentPrefilteredTexture);
        m_environment = read(view.environmentPrefilteredTexture, desc != nullptr ? desc->format : RHIFormat::Unknown,
                             RHITextureDimension::TextureCube);
    }
    m_exposure = builder.Read(scene.exposureState,
                              MakeRHIAccessSnapshot(RHIResourceState::ShaderResource, RHIShaderStage::Pixel));
}

SceneInputs::Views SceneInputs::Resolve(RenderGraphPassContext& context, const PipelineCache& pipelineCache) const
{
    // The pipeline cache keeps the neutral textures as long as the renderer lives.
    return {
        .color = context.GetTextureView(m_color),
        .depth = context.GetTextureView(m_depth),
        .volumetricLighting = m_volumetricLighting.IsValid() ? context.GetTextureView(m_volumetricLighting)
                                                             : pipelineCache.GetNeutralVolumetricLightingView().Get(),
        .environment = m_environment.IsValid() ? context.GetTextureView(m_environment)
                                               : pipelineCache.GetFallbackEnvironmentIBLCubemapView(),
        .exposure = context.GetBuffer(m_exposure),
    };
}

float32 SceneInputs::GetEnvironmentIntensity(const ViewData& view)
{
    return view.textureIBLEnabled != 0 && view.environmentPrefilteredTexture.IsValid() ? view.textureIBLIntensity
                                                                                       : 0.0f;
}
} // namespace RVX
