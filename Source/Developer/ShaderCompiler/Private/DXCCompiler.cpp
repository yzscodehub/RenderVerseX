#include "ShaderCompiler/ShaderCompiler.h"
#include "TrackingIncludeHandler.h"
#include "Core/Log.h"

// Include COM interface definitions before Windows.h to ensure
// IUnknown and IStream are available even with WIN32_LEAN_AND_MEAN
#include <unknwn.h>
#include <objidl.h>

#include <Windows.h>
#include <dxcapi.h>
#include <wrl/client.h>
#include <array>
#include <cctype>
#include <filesystem>
#include <cstring>

namespace RVX
{
    namespace
    {
        using Microsoft::WRL::ComPtr;

        std::wstring ToWide(const std::string& value)
        {
            if (value.empty())
                return {};

            int sizeNeeded = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
            std::wstring wide(sizeNeeded, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, wide.data(), sizeNeeded);
            if (!wide.empty() && wide.back() == L'\0')
                wide.pop_back();
            return wide;
        }

        const wchar_t* GetSM6Profile(RHIShaderStage stage)
        {
            switch (stage)
            {
                case RHIShaderStage::Vertex:        return L"vs_6_0";
                case RHIShaderStage::Pixel:         return L"ps_6_0";
                case RHIShaderStage::Compute:       return L"cs_6_0";
                case RHIShaderStage::Geometry:      return L"gs_6_0";
                case RHIShaderStage::Hull:          return L"hs_6_0";
                case RHIShaderStage::Domain:        return L"ds_6_0";
                // SM6.5+ features
                case RHIShaderStage::Mesh:          return L"ms_6_5";
                case RHIShaderStage::Amplification: return L"as_6_5";
                // DXR/Vulkan ray tracing shaders are compiled as libraries;
                // the concrete stage comes from HLSL [shader(...)] attributes.
                case RHIShaderStage::RayGeneration:
                case RHIShaderStage::AnyHit:
                case RHIShaderStage::ClosestHit:
                case RHIShaderStage::Miss:
                case RHIShaderStage::Intersection:
                case RHIShaderStage::Callable:
                    return L"lib_6_3";
                default: return L"vs_6_0";
            }
        }

        bool IsShaderModel5Stage(RHIShaderStage stage)
        {
            switch (stage)
            {
                case RHIShaderStage::Vertex:
                case RHIShaderStage::Pixel:
                case RHIShaderStage::Compute:
                case RHIShaderStage::Geometry:
                case RHIShaderStage::Hull:
                case RHIShaderStage::Domain:
                    return true;

                default:
                    return false;
            }
        }

        bool IsShaderModel6Stage(RHIShaderStage stage)
        {
            if (IsShaderModel5Stage(stage))
            {
                return true;
            }

            switch (stage)
            {
                case RHIShaderStage::Mesh:
                case RHIShaderStage::Amplification:
                case RHIShaderStage::RayGeneration:
                case RHIShaderStage::AnyHit:
                case RHIShaderStage::ClosestHit:
                case RHIShaderStage::Miss:
                case RHIShaderStage::Intersection:
                case RHIShaderStage::Callable:
                    return true;

                default:
                    return false;
            }
        }

        bool IsRayTracingStage(RHIShaderStage stage)
        {
            switch (stage)
            {
                case RHIShaderStage::RayGeneration:
                case RHIShaderStage::AnyHit:
                case RHIShaderStage::ClosestHit:
                case RHIShaderStage::Miss:
                case RHIShaderStage::Intersection:
                case RHIShaderStage::Callable:
                    return true;

                default:
                    return false;
            }
        }

        std::string NormalizePath(const char* path)
        {
            if (!path || !path[0])
            {
                return {};
            }

            std::error_code ec;
            std::filesystem::path fsPath(path);
            auto normalized = std::filesystem::weakly_canonical(fsPath, ec);
            if (ec)
            {
                normalized = std::filesystem::absolute(fsPath, ec);
            }
            return ec ? fsPath.string() : normalized.string();
        }

        uint64 ComputeMainSourceHash(const ShaderCompileOptions& options, const std::string& normalizedPath)
        {
            uint64 hash = normalizedPath.empty() ? 0 : ShaderSourceInfo::ComputeFileHash(normalizedPath);
            if (hash == 0 && options.sourceCode)
            {
                hash = ShaderSourceInfo::ComputeStringHash(options.sourceCode);
            }
            return hash;
        }

        void PopulateMainSourceInfo(ShaderCompileResult& result, const ShaderCompileOptions& options)
        {
            std::string mainPath = NormalizePath(options.sourcePath);
            if (mainPath.empty())
            {
                return;
            }

            result.sourceInfo.mainFile = mainPath;
            result.sourceInfo.fileHashes[mainPath] = ComputeMainSourceHash(options, mainPath);
            result.sourceInfo.combinedHash = result.sourceInfo.ComputeCombinedHash();
        }

        ComPtr<IDxcIncludeHandler> CreateTrackedIncludeHandler(
            const ComPtr<IDxcUtils>& utils,
            const ComPtr<IDxcIncludeHandler>& fallback,
            const ShaderCompileOptions& options,
            TrackingIncludeHandler*& outTrackingHandler)
        {
            outTrackingHandler = nullptr;
            if (!utils || !options.sourcePath || !options.sourcePath[0])
            {
                return fallback;
            }

            std::filesystem::path sourcePath(options.sourcePath);
            std::filesystem::path baseDir = sourcePath.parent_path();
            auto* trackingHandler = new TrackingIncludeHandler(utils, baseDir);

            std::string mainPath = NormalizePath(options.sourcePath);
            trackingHandler->SetMainFile(mainPath, ComputeMainSourceHash(options, mainPath));

            ComPtr<IDxcIncludeHandler> includeHandler;
            includeHandler.Attach(trackingHandler);
            outTrackingHandler = trackingHandler;
            return includeHandler;
        }

        void CaptureSourceInfo(
            ShaderCompileResult& result,
            TrackingIncludeHandler* trackingHandler,
            const ShaderCompileOptions& options)
        {
            if (trackingHandler)
            {
                result.sourceInfo = trackingHandler->GetSourceInfo();
                result.sourceInfo.combinedHash = result.sourceInfo.ComputeCombinedHash();
                return;
            }

            PopulateMainSourceInfo(result, options);
        }
    }

    class DXCShaderCompiler final : public IShaderCompiler
    {
    public:
        DXCShaderCompiler()
        {
            if (FAILED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(&m_utils))) ||
                FAILED(DxcCreateInstance(CLSID_DxcCompiler, IID_PPV_ARGS(&m_compiler))))
            {
                m_utils.Reset();
                m_compiler.Reset();
                RVX_CORE_ERROR("DXCShaderCompiler: Failed to initialize DXC");
                return;
            }

            if (m_utils)
            {
                m_utils->CreateDefaultIncludeHandler(&m_includeHandler);
            }

            RVX_CORE_INFO("DXCShaderCompiler: Initialized with DXC support");
        }

        ShaderCompileSupport QuerySupport(
            const ShaderCompileOptions& options) const override
        {
            switch (options.targetBackend)
            {
                case RHIBackendType::DX12:
                case RHIBackendType::Vulkan:
                    if (!IsShaderModel6Stage(options.stage))
                    {
                        return {
                            ShaderCompileSupportCode::StageUnsupported,
                            "DXC does not support the requested shader stage"};
                    }
                    if (!m_utils || !m_compiler)
                    {
                        return {
                            ShaderCompileSupportCode::RuntimeCompilerUnavailable,
                            "DXC not initialized"};
                    }
                    return ShaderCompileSupport::Supported();

                default:
                    return {
                        ShaderCompileSupportCode::BackendUnsupported,
                        "DXC shader compiler does not support the requested backend"};
            }
        }

        ShaderCompileResult Compile(const ShaderCompileOptions& options) override
        {
            ShaderCompileResult result;
            if (!options.sourceCode || !options.entryPoint)
            {
                result.errorMessage = "Missing shader source or entry point";
                return result;
            }

            const ShaderCompileSupport support = QuerySupport(options);
            if (!support.IsSupported())
            {
                result.errorMessage = support.reason;
                return result;
            }

            // Route to appropriate compiler based on backend
            switch (options.targetBackend)
            {
                case RHIBackendType::DX12:
                    // Use DXC for DX12 (SM6.x support)
                    return CompileWithDXC_DX12(options);

                case RHIBackendType::Vulkan:
                    // Use DXC with SPIRV output
                    return CompileWithDXC_SPIRV(options);

                default:
                    result.errorMessage = support.reason;
                    return result;
            }
        }

    private:
        // =========================================================================
        // =========================================================================
        // =========================================================================
        // DXC Compilation for DX12 (SM6.x)
        // =========================================================================
        ShaderCompileResult CompileWithDXC_DX12(const ShaderCompileOptions& options)
        {
            ShaderCompileResult result;

            if (!m_utils || !m_compiler)
            {
                result.errorMessage = "DXC not initialized";
                return result;
            }

            DxcBuffer sourceBuffer{};
            sourceBuffer.Ptr = options.sourceCode;
            sourceBuffer.Size = strlen(options.sourceCode);
            sourceBuffer.Encoding = DXC_CP_UTF8;

            std::wstring entryW = ToWide(options.entryPoint);
            std::wstring profileW;
            const wchar_t* profile = nullptr;

            // Use SM6.0+ profile for DX12
            if (options.targetProfile && options.targetProfile[0])
            {
                profileW = ToWide(options.targetProfile);
                profile = profileW.c_str();
            }
            else
            {
                profile = GetSM6Profile(options.stage);
            }

            std::vector<LPCWSTR> args;
            std::vector<std::wstring> localDefines;
            std::wstring includeDir;

            args.push_back(L"-E"); args.push_back(entryW.c_str());
            args.push_back(L"-T"); args.push_back(profile);

            // Optimization and debug flags
            if (options.enableDebugInfo)
            {
                args.push_back(L"-Zi");
                args.push_back(L"-Qembed_debug");
            }

            if (ResolveShaderOptimizationMode(options) == ShaderOptimizationMode::Level3)
            {
                args.push_back(L"-O3");
            }
            else
            {
                args.push_back(L"-Od");
            }

            // DX12 specific: Enable modern HLSL features
            args.push_back(L"-HV");
            args.push_back(L"2021");

            // Column-major matrices match GLM storage used by the engine.
            args.push_back(L"-Zpc");

            // Include directory
            if (options.sourcePath)
            {
                std::filesystem::path path = std::filesystem::path(options.sourcePath).parent_path();
                if (!path.empty())
                {
                    args.push_back(L"-I");
                    includeDir = path.wstring();
                    args.push_back(includeDir.c_str());
                }
            }

            // Defines
            for (const auto& def : options.defines)
            {
                std::wstring macro = ToWide(def.name + "=" + def.value);
                args.push_back(L"-D");
                localDefines.emplace_back(std::move(macro));
                args.push_back(localDefines.back().c_str());
            }

            TrackingIncludeHandler* trackingHandler = nullptr;
            ComPtr<IDxcIncludeHandler> includeHandler = CreateTrackedIncludeHandler(
                m_utils,
                m_includeHandler,
                options,
                trackingHandler);

            ComPtr<IDxcResult> dxcResult;
            HRESULT hr = m_compiler->Compile(
                &sourceBuffer,
                args.data(),
                static_cast<uint32_t>(args.size()),
                includeHandler.Get(),
                IID_PPV_ARGS(&dxcResult));

            if (FAILED(hr) || !dxcResult)
            {
                result.errorMessage = "DXC compile failed to start";
                return result;
            }

            HRESULT status = S_OK;
            dxcResult->GetStatus(&status);
            if (FAILED(status))
            {
                ComPtr<IDxcBlobUtf8> errors;
                if (SUCCEEDED(dxcResult->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr)) && errors)
                {
                    result.errorMessage.assign(errors->GetStringPointer(), errors->GetStringLength());
                }
                else
                {
                    result.errorMessage = "DXC compile failed with unknown error";
                }
                return result;
            }

            ComPtr<IDxcBlob> shaderBlob;
            if (FAILED(dxcResult->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&shaderBlob), nullptr)) || !shaderBlob)
            {
                result.errorMessage = "DXC output blob missing";
                return result;
            }

            result.success = true;
            result.bytecode.resize(shaderBlob->GetBufferSize());
            std::memcpy(result.bytecode.data(), shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize());
            result.reflection = ReflectShader(
                RHIBackendType::DX12,
                options.stage,
                result.bytecode,
                options.entryPoint);
            CaptureSourceInfo(result, trackingHandler, options);

            RVX_CORE_DEBUG("DXCShaderCompiler: Compiled DX12 shader with profile {}",
                options.targetProfile ? options.targetProfile : "auto");

            return result;
        }

        // =========================================================================
        // DXC Compilation for Vulkan (SPIR-V)
        // =========================================================================
        ShaderCompileResult CompileWithDXC_SPIRV(const ShaderCompileOptions& options)
        {
            ShaderCompileResult result;

            if (!m_utils || !m_compiler)
            {
                result.errorMessage = "DXC not initialized";
                return result;
            }

            DxcBuffer sourceBuffer{};
            sourceBuffer.Ptr = options.sourceCode;
            sourceBuffer.Size = strlen(options.sourceCode);
            sourceBuffer.Encoding = DXC_CP_UTF8;

            std::wstring entryW = ToWide(options.entryPoint);
            std::wstring profileOverride;
            const wchar_t* profile = nullptr;
            if (options.targetProfile && options.targetProfile[0])
            {
                profileOverride = ToWide(options.targetProfile);
                profile = profileOverride.c_str();
            }
            else
            {
                profile = GetSM6Profile(options.stage);
            }

            std::vector<LPCWSTR> args;
            std::vector<std::wstring> localDefines;
            std::wstring includeDir;
            args.push_back(L"-E"); args.push_back(entryW.c_str());
            args.push_back(L"-T"); args.push_back(profile);

            if (options.enableDebugInfo)
            {
                args.push_back(L"-Zi");
                args.push_back(L"-Qembed_debug");
            }

            if (ResolveShaderOptimizationMode(options) == ShaderOptimizationMode::Disabled)
            {
                args.push_back(L"-Od");
            }
            else
            {
                args.push_back(L"-O3");
            }

            // SPIR-V output
            args.push_back(L"-HV");
            args.push_back(L"2021");
            args.push_back(L"-Zpc");
            args.push_back(L"-spirv");
            args.push_back(L"-fvk-use-dx-position-w");

            // DXC's reflection annotations declare VK_GOOGLE extensions that
            // are not required by the Vulkan 1.2 production baseline.
            args.push_back(L"-fvk-use-dx-layout");
            args.push_back(L"-fspv-target-env=vulkan1.2");
            if (IsRayTracingStage(options.stage))
            {
                // Constrain DXC's SPIR-V capability inference to the two
                // extensions used by the production Vulkan RT path. The
                // ray-tracing library uses TraceRay (not inline queries)
                // and bindless material resources indexed with
                // NonUniformResourceIndex. Do not enable RayQueryKHR:
                // the runtime intentionally neither enables nor
                // advertises inline ray-query support.
                args.push_back(L"-fspv-extension=SPV_KHR_ray_tracing");
                args.push_back(L"-fspv-extension=SPV_EXT_descriptor_indexing");
            }

            if (options.sourcePath)
            {
                std::filesystem::path path = std::filesystem::path(options.sourcePath).parent_path();
                if (!path.empty())
                {
                    args.push_back(L"-I");
                    includeDir = path.wstring();
                    args.push_back(includeDir.c_str());
                }
            }

            for (const auto& def : options.defines)
            {
                std::wstring macro = ToWide(def.name + "=" + def.value);
                args.push_back(L"-D");
                localDefines.emplace_back(std::move(macro));
                args.push_back(localDefines.back().c_str());
            }

            TrackingIncludeHandler* trackingHandler = nullptr;
            ComPtr<IDxcIncludeHandler> includeHandler = CreateTrackedIncludeHandler(
                m_utils,
                m_includeHandler,
                options,
                trackingHandler);

            ComPtr<IDxcResult> dxcResult;
            HRESULT hr = m_compiler->Compile(
                &sourceBuffer,
                args.data(),
                static_cast<uint32_t>(args.size()),
                includeHandler.Get(),
                IID_PPV_ARGS(&dxcResult));

            if (FAILED(hr) || !dxcResult)
            {
                result.errorMessage = "DXC compile failed to start";
                return result;
            }

            HRESULT status = S_OK;
            dxcResult->GetStatus(&status);
            if (FAILED(status))
            {
                ComPtr<IDxcBlobUtf8> errors;
                if (SUCCEEDED(dxcResult->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr)) && errors)
                {
                    result.errorMessage.assign(errors->GetStringPointer(), errors->GetStringLength());
                }
                else
                {
                    result.errorMessage = "DXC compile failed with unknown error";
                }
                return result;
            }

            ComPtr<IDxcBlob> shaderBlob;
            if (FAILED(dxcResult->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&shaderBlob), nullptr)) || !shaderBlob)
            {
                result.errorMessage = "DXC output blob missing";
                return result;
            }

            result.success = true;
            result.bytecode.resize(shaderBlob->GetBufferSize());
            std::memcpy(result.bytecode.data(), shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize());
            result.reflection = ReflectShader(
                RHIBackendType::Vulkan,
                options.stage,
                result.bytecode,
                options.entryPoint);
            CaptureSourceInfo(result, trackingHandler, options);
            return result;
        }

    private:
        ComPtr<IDxcUtils> m_utils;
        ComPtr<IDxcCompiler3> m_compiler;
        ComPtr<IDxcIncludeHandler> m_includeHandler;
    };

    std::unique_ptr<IShaderCompiler> CreateDXCShaderCompiler()
    {
        return std::make_unique<DXCShaderCompiler>();
    }
} // namespace RVX
