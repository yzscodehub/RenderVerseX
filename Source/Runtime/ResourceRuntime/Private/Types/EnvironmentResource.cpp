#include "Resource/Types/EnvironmentResource.h"

#include <utility>

namespace RVX::Resource
{

bool EnvironmentResourceData::IsStructurallyValid() const noexcept
{
    if (localIrradiance)
    {
        const ResourceId id = localIrradiance.GetId();
        const TextureMetadata& atlas = localIrradiance->GetMetadata();
        if (id == InvalidResourceId || id == environment.GetId() || id == irradiance.GetId() ||
            id == prefiltered.GetId() || id == brdfLUT.GetId() ||
            atlas.format != TextureFormat::RGBA16F || atlas.usage != TextureUsage::Data ||
            atlas.isArray || atlas.isCubemap || atlas.isSRGB || atlas.arrayLayers != 1 ||
            atlas.depth != 1 || atlas.mipLevels != 1 || atlas.width < 16 || atlas.width > 512 ||
            atlas.width % 8 != 0 || atlas.height < 5 || atlas.height > 4097 ||
            localIrradiance->IsDefaultFallback() || localIrradiance->IsStreamingPlaceholder())
        {
            return false;
        }
    }
    return environment.IsValid() && irradiance.IsValid() &&
           prefiltered.IsValid() && brdfLUT.IsValid() &&
           environment.GetId() != InvalidResourceId &&
           irradiance.GetId() != InvalidResourceId &&
           prefiltered.GetId() != InvalidResourceId &&
           brdfLUT.GetId() != InvalidResourceId &&
           environmentResolution != 0 && irradianceResolution != 0 &&
           prefilteredResolution != 0 && prefilteredMipLevels != 0 &&
           brdfLUTResolution != 0 && intensity > 0.0f;
}

bool EnvironmentResourceData::IsValid() const noexcept
{
    return IsStructurallyValid() && environment.IsLoaded() &&
           irradiance.IsLoaded() && prefiltered.IsLoaded() && brdfLUT.IsLoaded() &&
           (!localIrradiance || localIrradiance.IsLoaded());
}

size_t EnvironmentResource::GetMemoryUsage() const
{
    return sizeof(*this) + m_data.sourcePath.native().size() *
                               sizeof(std::filesystem::path::value_type);
}

size_t EnvironmentResource::GetGPUMemoryUsage() const
{
    size_t bytes = 0;
    const TextureHandle textures[] = {
        m_data.environment,
        m_data.irradiance,
        m_data.prefiltered,
        m_data.brdfLUT,
        m_data.localIrradiance};
    for (const TextureHandle& texture : textures)
    {
        if (texture.IsValid())
            bytes += texture->GetGPUMemoryUsage();
    }
    return bytes;
}

std::vector<ResourceId> EnvironmentResource::GetRequiredDependencies() const
{
    std::vector<ResourceId> dependencies;
    dependencies.reserve(m_data.localIrradiance ? 5 : 4);
    const TextureHandle textures[] = {
        m_data.environment,
        m_data.irradiance,
        m_data.prefiltered,
        m_data.brdfLUT,
        m_data.localIrradiance};
    for (const TextureHandle& texture : textures)
    {
        if (texture.IsValid())
            dependencies.push_back(texture->GetId());
    }
    return dependencies;
}

bool EnvironmentResource::SetData(EnvironmentResourceData data)
{
    if (!data.IsValid())
    {
        SetState(ResourceState::Failed);
        return false;
    }
    m_data = std::move(data);
    SetState(ResourceState::Loaded);
    return true;
}

bool EnvironmentResource::SetPreparedData(EnvironmentResourceData data)
{
    if (!data.IsStructurallyValid() || IsLoaded())
    {
        return false;
    }
    m_data = std::move(data);
    return true;
}

} // namespace RVX::Resource
