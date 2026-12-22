#pragma once

#include "RHI/RHI.h"
#include "ShaderContracts/ShaderProgramProvider.h"

#include <filesystem>
#include <string>
#include <vector>

namespace RVX
{
struct ShaderProgramMetadata
{
    bool success = false;
    std::string errorMessage;
    ShaderReflection reflection;
    uint64 contentHash = 0;
};

struct RenderShaderLoadDesc
{
    std::string path;
    std::string entryPoint;
    RHIShaderStage stage = RHIShaderStage::None;
    RHIBackendType backend = RHIBackendType::None;
    std::string targetProfile;
    std::vector<ShaderMacro> defines;
    bool enableDebugInfo = false;
    bool enableOptimization = true;
};

struct RenderShaderLoadResult
{
    RHIShaderRef shader;
    ShaderProgramMetadata compileResult;
};

/** Loads logical shader programs without owning feature selection or pipelines. */
class RenderShaderProgramLoader final
{
public:
    RenderShaderProgramLoader(IShaderProgramProvider& provider,
                              std::filesystem::path shaderRoot);
    [[nodiscard]] RenderShaderLoadResult LoadFromFile(
        IRHIDevice* device, const RenderShaderLoadDesc& desc);

private:
    IShaderProgramProvider& m_provider;
    std::filesystem::path m_shaderRoot;
};
} // namespace RVX
