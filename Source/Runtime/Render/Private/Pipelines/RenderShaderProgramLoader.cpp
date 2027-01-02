#include "Render/Pipelines/RenderShaderProgramLoader.h"

#include <algorithm>
#include <utility>

namespace RVX
{
RenderShaderProgramLoader::RenderShaderProgramLoader(
    IShaderProgramProvider& provider, std::filesystem::path shaderRoot)
    : m_provider(provider)
    , m_shaderRoot(std::move(shaderRoot))
{
}

RenderShaderLoadResult RenderShaderProgramLoader::LoadFromFile(
    IRHIDevice* device,
    const RenderShaderLoadDesc& desc)
{
    RenderShaderLoadResult loaded;
    if (device == nullptr)
    {
        loaded.compileResult.errorMessage = "RHI device is unavailable";
        return loaded;
    }

    ShaderProgramRequest request;
    const std::filesystem::path requestedPath(desc.path);
    const std::filesystem::path relative =
        requestedPath.lexically_relative(m_shaderRoot);
    std::string canonicalRelative;
    bool isContained = !relative.empty() &&
        !relative.is_absolute() && !relative.has_root_path();
    if (isContained)
    {
        std::string value = relative.generic_string();
        std::replace(value.begin(), value.end(), '\\', '/');
        size_t offset = 0;
        while (offset <= value.size())
        {
            const size_t separator = value.find('/', offset);
            const size_t count = separator == std::string::npos
                ? value.size() - offset
                : separator - offset;
            const std::string component = value.substr(offset, count);
            if (!component.empty() && component != ".")
            {
                if (component == "..")
                {
                    isContained = false;
                    break;
                }
                if (!canonicalRelative.empty())
                {
                    canonicalRelative.push_back('/');
                }
                canonicalRelative += component;
            }
            if (separator == std::string::npos)
            {
                break;
            }
            offset = separator + 1;
        }
    }
    request.logicalAssetId = isContained && !canonicalRelative.empty()
        ? canonicalRelative
        : requestedPath.generic_string();
    request.stage = desc.stage;
    request.entryPoint = desc.entryPoint;
    request.backend = desc.backend;
    request.defines = desc.defines;

    ShaderProgramResult result = m_provider.Load(*device, request);
    loaded.shader = result.shader;
    loaded.compileResult.success = result.Succeeded();
    loaded.compileResult.errorMessage = std::move(result.diagnostic);
    loaded.compileResult.reflection = std::move(result.reflection);
    loaded.compileResult.contentHash = result.contentHash;
    return loaded;
}
} // namespace RVX
