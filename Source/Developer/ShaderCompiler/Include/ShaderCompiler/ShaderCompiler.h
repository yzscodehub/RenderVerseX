#pragma once

#include "RHI/RHIDefinitions.h"
#include "ShaderContracts/ShaderProgramProvider.h"
#include "ShaderCompiler/ShaderReflection.h"
#include "ShaderCompiler/ShaderSourceInfo.h"

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace RVX
{
    // =============================================================================
    // Shader Compile Options
    // =============================================================================
    struct ShaderCompileOptions
    {
        RHIShaderStage stage = RHIShaderStage::None;
        const char* entryPoint = "main";
        const char* sourceCode = nullptr;
        const char* sourcePath = nullptr;
        const char* targetProfile = nullptr;
        std::vector<ShaderMacro> defines;
        RHIBackendType targetBackend = RHIBackendType::DX12;
        bool enableDebugInfo = false;
        bool enableOptimization = true;
    };

    /** @brief Backend-neutral optimization policy selected for a shader compile. */
    enum class ShaderOptimizationMode : uint8
    {
        Disabled = 0,
        Level3,
    };

    /**
     * @brief Resolve optimization independently from debug-information emission.
     *
     * Debug information must not silently change optimization semantics. Every
     * backend consumes this policy so identical compile options select the same
     * optimization level for DXIL, SPIR-V, and compatibility bytecode.
     */
    [[nodiscard]] constexpr ShaderOptimizationMode ResolveShaderOptimizationMode(
        const ShaderCompileOptions& options) noexcept
    {
        return options.enableOptimization
            ? ShaderOptimizationMode::Level3
            : ShaderOptimizationMode::Disabled;
    }

    // =============================================================================
    // Shader Compile Result
    // =============================================================================
    struct ShaderCompileResult
    {
        bool success = false;
        std::vector<uint8> bytecode;
        std::string errorMessage;
        uint64 permutationHash = 0;
        ShaderReflection reflection;
        ShaderSourceInfo sourceInfo;
    };

    // =============================================================================
    // Shader Compiler Capability
    // =============================================================================
    /** @brief Stable classification for shader compiler capability queries. */
    enum class ShaderCompileSupportCode : uint8
    {
        Supported = 0,
        RuntimeCompilerUnavailable,
        BackendUnsupported,
        StageUnsupported,
    };

    /** @brief Result of querying a compiler for a backend/stage combination. */
    struct ShaderCompileSupport
    {
        ShaderCompileSupportCode code = ShaderCompileSupportCode::RuntimeCompilerUnavailable;
        std::string reason;

        [[nodiscard]] bool IsSupported() const
        {
            return code == ShaderCompileSupportCode::Supported;
        }

        static ShaderCompileSupport Supported()
        {
            return {ShaderCompileSupportCode::Supported, {}};
        }
    };

    // =============================================================================
    // Shader Compiler Interface
    // =============================================================================
    class IShaderCompiler
    {
    public:
        virtual ~IShaderCompiler() = default;

        /** @brief Query support without attempting compilation. */
        [[nodiscard]] virtual ShaderCompileSupport QuerySupport(
            const ShaderCompileOptions& options) const = 0;
        virtual ShaderCompileResult Compile(const ShaderCompileOptions& options) = 0;
    };

    // =============================================================================
    // Factory
    // =============================================================================
    std::unique_ptr<IShaderCompiler> CreateShaderCompiler();
} // namespace RVX
