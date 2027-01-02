#include "Core/Log.h"
#include "ShaderContracts/ShaderArtifact.h"
#include "ShaderCompiler/ShaderCacheFormat.h"
#include "ShaderCompiler/ShaderCacheManager.h"
#include "ShaderCompiler/ShaderCompiler.h"
#include "ShaderCompiler/ShaderCompileService.h"
#include "ShaderCompiler/ShaderHotReloader.h"
#include "ShaderContracts/ShaderLayout.h"
#include "ShaderCompiler/ShaderManager.h"
#include "ShaderCompiler/ShaderPermutation.h"
#include "RHI/RHI.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{
    namespace fs = std::filesystem;

    class ShaderCompilerValidationFixture : public ::testing::Test
    {
    protected:
        static void SetUpTestSuite()
        {
            RVX::Log::Initialize();
        }

        static void TearDownTestSuite()
        {
            RVX::Log::Shutdown();
        }
    };

    class TempDirectory
    {
    public:
        explicit TempDirectory(const char* prefix)
        {
            const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
            m_path = fs::temp_directory_path() / (std::string(prefix) + "_" + std::to_string(ticks));
            fs::create_directories(m_path);
        }

        ~TempDirectory()
        {
            std::error_code ec;
            fs::remove_all(m_path, ec);
        }

        const fs::path& Path() const { return m_path; }

    private:
        fs::path m_path;
    };

    void WriteTextFile(const fs::path& path, const std::string& text)
    {
        fs::create_directories(path.parent_path());
        std::ofstream file(path, std::ios::binary);
        file << text;
    }

    std::string ReadTextFile(const fs::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return {
            std::istreambuf_iterator<char>(file),
            std::istreambuf_iterator<char>()};
    }

    bool HasTrackedInclude(
        const RVX::ShaderCompileResult& result,
        const char* filename)
    {
        return std::any_of(
            result.sourceInfo.includeFiles.begin(),
            result.sourceInfo.includeFiles.end(),
            [filename](const std::string& include)
            {
                return fs::path(include).filename() == filename;
            });
    }

    bool HasVertexInput(
        const RVX::ShaderCompileResult& result,
        const char* semantic,
        RVX::uint32 semanticIndex)
    {
        return std::any_of(
            result.reflection.inputs.begin(),
            result.reflection.inputs.end(),
            [semantic, semanticIndex](
                const RVX::ShaderReflection::InputAttribute& input)
            {
                return input.semantic == semantic &&
                       input.semanticIndex == semanticIndex &&
                       !input.systemValue;
            });
    }

    bool HasResourceBinding(
        const RVX::ShaderCompileResult& result,
        const char* name)
    {
        return std::any_of(
            result.reflection.resources.begin(),
            result.reflection.resources.end(),
            [name](const RVX::ShaderReflection::ResourceBinding& resource)
            {
                return resource.name == name;
            });
    }

    bool HasDXILContainerHeader(const std::vector<RVX::uint8>& bytecode)
    {
        return bytecode.size() >= 4 &&
               bytecode[0] == static_cast<RVX::uint8>('D') &&
               bytecode[1] == static_cast<RVX::uint8>('X') &&
               bytecode[2] == static_cast<RVX::uint8>('B') &&
               bytecode[3] == static_cast<RVX::uint8>('C');
    }

    bool HasSPIRVHeader(const std::vector<RVX::uint8>& bytecode)
    {
        if (bytecode.size() < sizeof(RVX::uint32))
        {
            return false;
        }

        RVX::uint32 magic = 0;
        std::memcpy(&magic, bytecode.data(), sizeof(magic));
        return magic == 0x07230203u;
    }

    bool HasSPIRVExtension(
        const std::vector<RVX::uint8>& bytecode,
        std::string_view extension)
    {
        return std::search(
                   bytecode.begin(),
                   bytecode.end(),
                   extension.begin(),
                   extension.end(),
                   [](RVX::uint8 byte, char character)
                   {
                       return byte == static_cast<RVX::uint8>(character);
                   }) != bytecode.end();
    }

    bool HasSPIRVCapability(
        const std::vector<RVX::uint8>& bytecode,
        RVX::uint32 expectedCapability)
    {
        constexpr RVX::uint32 SPIRV_CAPABILITY_OPCODE = 17u;
        constexpr size_t SPIRV_HEADER_WORD_COUNT = 5u;

        if (!HasSPIRVHeader(bytecode) ||
            bytecode.size() % sizeof(RVX::uint32) != 0u)
        {
            return false;
        }

        const size_t wordCount = bytecode.size() / sizeof(RVX::uint32);
        for (size_t wordIndex = SPIRV_HEADER_WORD_COUNT;
             wordIndex < wordCount;)
        {
            RVX::uint32 instruction = 0;
            std::memcpy(
                &instruction,
                bytecode.data() + wordIndex * sizeof(RVX::uint32),
                sizeof(instruction));

            const RVX::uint32 instructionWordCount = instruction >> 16u;
            const RVX::uint32 opcode = instruction & 0xffffu;
            if (instructionWordCount == 0u ||
                instructionWordCount > wordCount - wordIndex)
            {
                return false;
            }

            if (opcode == SPIRV_CAPABILITY_OPCODE && instructionWordCount >= 2u)
            {
                RVX::uint32 capability = 0;
                std::memcpy(
                    &capability,
                    bytecode.data() + (wordIndex + 1u) * sizeof(RVX::uint32),
                    sizeof(capability));
                if (capability == expectedCapability)
                {
                    return true;
                }
            }

            wordIndex += instructionWordCount;
        }

        return false;
    }

    struct SurfaceShaderCompileCase
    {
        const char* label = nullptr;
        const char* filename = nullptr;
        RVX::RHIShaderStage stage = RVX::RHIShaderStage::None;
        const char* entryPoint = nullptr;
        bool requiresTexCoord1 = false;
        const char* defineName = nullptr;
        const char* defineValue = nullptr;
        bool gpuSceneRasterOnly = false;
        const char* requiredResource = nullptr;
    };

    constexpr std::array<SurfaceShaderCompileCase, 22> GFX06_SURFACE_SHADER_CASES = {{
        // DefaultLit is used by direct, GPU-driven, and GPU-scene raster paths.
        {"DefaultLit PS", "DefaultLit.hlsl", RVX::RHIShaderStage::Pixel, "PSMain", false},
        {"DefaultLit ThinTransmission PS", "DefaultLit.hlsl", RVX::RHIShaderStage::Pixel, "PSForwardTranslucencyGuarded", false},
        {"DefaultLit Forward surface data PS", "DefaultLit.hlsl", RVX::RHIShaderStage::Pixel, "PSForwardSurfaceData", false},
        {"DefaultLit VS direct", "DefaultLit.hlsl", RVX::RHIShaderStage::Vertex, "VSMain", true},
        {"DefaultLit VS rigid", "DefaultLit.hlsl", RVX::RHIShaderStage::Vertex, "VSMainRigid", true},
        {"DefaultLit VS GPU-driven", "DefaultLit.hlsl", RVX::RHIShaderStage::Vertex, "VSMainGPUDriven", true, nullptr, nullptr, false, "GPUDrivenInstances"},
        {"DefaultLit VS instanced material", "DefaultLit.hlsl", RVX::RHIShaderStage::Vertex, "VSMainInstancedMaterial", true, nullptr, nullptr, false, "GPUDrivenInstances"},
        {"DefaultLit VS GPU-scene", "DefaultLit.hlsl", RVX::RHIShaderStage::Vertex, "VSMainGPUScene", true, "RVX_GPU_SCENE_RASTER", "1", true, "GPUSceneRasterCandidates"},
        {"DefaultLit VS GPU-scene instanced material", "DefaultLit.hlsl", RVX::RHIShaderStage::Vertex, "VSMainGPUSceneInstancedMaterial", true, "RVX_GPU_SCENE_RASTER", "1", true, "GPUSceneRasterCandidates"},

        // DepthOnly supplies both the depth-prepass and raster shadow caster.
        {"Shadow VS direct", "DepthOnly.hlsl", RVX::RHIShaderStage::Vertex, "VSMain", false},
        {"Shadow VS rigid", "DepthOnly.hlsl", RVX::RHIShaderStage::Vertex, "VSMainRigid", false},
        {"Shadow VS GPU-driven", "DepthOnly.hlsl", RVX::RHIShaderStage::Vertex, "VSMainGPUDriven", false, nullptr, nullptr, false, "GPUDrivenInstances"},
        {"Shadow VS GPU-scene", "DepthOnly.hlsl", RVX::RHIShaderStage::Vertex, "VSMainGPUScene", false, "RVX_GPU_SCENE_RASTER", "1", true, "GPUSceneRasterCandidates"},
        {"Shadow VS masked", "DepthOnly.hlsl", RVX::RHIShaderStage::Vertex, "VSMainMasked", true},
        {"Shadow VS masked rigid", "DepthOnly.hlsl", RVX::RHIShaderStage::Vertex, "VSMainMaskedRigid", true},
        {"Shadow PS masked", "DepthOnly.hlsl", RVX::RHIShaderStage::Pixel, "PSMainMasked", false},

        // ObjectVelocity has a direct/skinned family; it intentionally does not
        // advertise a GPU-scene entry point until motion history is published
        // through that path as well.
        {"ObjectVelocity VS skinned", "ObjectVelocity.hlsl", RVX::RHIShaderStage::Vertex, "VSMain", false},
        {"ObjectVelocity VS rigid", "ObjectVelocity.hlsl", RVX::RHIShaderStage::Vertex, "VSMainRigid", false},
        {"ObjectVelocity VS masked", "ObjectVelocity.hlsl", RVX::RHIShaderStage::Vertex, "VSMainMasked", true},
        {"ObjectVelocity VS masked rigid", "ObjectVelocity.hlsl", RVX::RHIShaderStage::Vertex, "VSMainMaskedRigid", true},
        {"ObjectVelocity PS", "ObjectVelocity.hlsl", RVX::RHIShaderStage::Pixel, "PSMain", false},
        {"ObjectVelocity PS masked", "ObjectVelocity.hlsl", RVX::RHIShaderStage::Pixel, "PSMainMasked", false},
    }};

    bool SupportsGPUSceneRaster(RVX::RHIBackendType backend)
    {
        return backend == RVX::RHIBackendType::DX12 || backend == RVX::RHIBackendType::Vulkan;
    }

    void VerifyGFX06SurfaceShaderMatrix(
        RVX::IShaderCompiler& compiler,
        RVX::RHIBackendType backend)
    {
        const fs::path shaderDirectory =
            fs::path(RVX_SOURCE_DIR) / "Source" / "Runtime" / "Render" /
            "Shaders";
        size_t expectedCaseCount = 0;
        size_t compiledCaseCount = 0;
        for (const SurfaceShaderCompileCase& shaderCase : GFX06_SURFACE_SHADER_CASES)
        {
            if (!shaderCase.gpuSceneRasterOnly || SupportsGPUSceneRaster(backend))
            {
                ++expectedCaseCount;
            }
        }

        for (const SurfaceShaderCompileCase& shaderCase : GFX06_SURFACE_SHADER_CASES)
        {
            const fs::path shaderPath = shaderDirectory / shaderCase.filename;
            SCOPED_TRACE(
                std::string(shaderCase.label) + " for backend " +
                std::to_string(static_cast<RVX::uint32>(backend)));

            // GPU-scene raster is deliberately not a compatibility-backend
            // fallback. The feature is only a production permutation on the
            // backends with the qualified GPU-scene resource model.
            if (shaderCase.gpuSceneRasterOnly && !SupportsGPUSceneRaster(backend))
            {
                continue;
            }
            ++compiledCaseCount;

            if (!fs::exists(shaderPath))
            {
                ADD_FAILURE() << "Missing renderer shader: " << shaderPath.string();
                continue;
            }

            const std::string source = ReadTextFile(shaderPath);
            if (source.empty())
            {
                ADD_FAILURE() << "Failed to read renderer shader: " << shaderPath.string();
                continue;
            }

            const std::string shaderPathString = shaderPath.string();
            RVX::ShaderCompileOptions options;
            options.stage = shaderCase.stage;
            options.entryPoint = shaderCase.entryPoint;
            options.sourceCode = source.c_str();
            options.sourcePath = shaderPathString.c_str();
            options.targetBackend = backend;
            options.enableOptimization = false;
            if (shaderCase.defineName != nullptr)
            {
                options.defines.push_back({shaderCase.defineName, shaderCase.defineValue});
            }

            const RVX::ShaderCompileSupport support = compiler.QuerySupport(options);
            ASSERT_TRUE(support.IsSupported())
                << "Compiler does not support " << shaderCase.label
                << ": " << support.reason;

            const RVX::ShaderCompileResult result = compiler.Compile(options);
            ASSERT_TRUE(result.success)
                << "Failed to compile " << shaderCase.label
                << ": " << result.errorMessage;

            ASSERT_TRUE(result.reflection.valid)
                << shaderCase.label << " did not produce reflection";
            ASSERT_FALSE(result.bytecode.empty())
                << shaderCase.label << " did not produce bytecode";
            if (std::string_view(shaderCase.entryPoint) == "PSForwardSurfaceData")
            {
                // The reflection guide is a sixth, independent MRT. It must
                // never overwrite the canonical normal/roughness attachment.
                ASSERT_EQ(result.reflection.outputs.size(), 6u);
                const auto guide = std::find_if(
                    result.reflection.outputs.begin(), result.reflection.outputs.end(),
                    [backend](const RVX::ShaderReflection::InputAttribute& output)
                    {
                        // HLSL semantics are case-insensitive.
                        std::string semantic = output.semantic;
                        std::transform(semantic.begin(), semantic.end(), semantic.begin(),
                            [](unsigned char value) { return static_cast<char>(std::toupper(value)); });
                        return backend == RVX::RHIBackendType::DX12
                            ? semantic == "SV_TARGET" && output.semanticIndex == 5u
                            : output.location == 5u;
                    });
                ASSERT_NE(guide, result.reflection.outputs.end());
                EXPECT_EQ(guide->format, RVX::RHIFormat::RGBA32_FLOAT);
                EXPECT_TRUE(HasTrackedInclude(result, "LayeredIndirectSpecular.hlsli"));
            }
            ASSERT_TRUE(HasTrackedInclude(result, "SurfaceMaterial.hlsli"))
                << shaderCase.label << " did not track the shared material surface contract";

            if (backend == RVX::RHIBackendType::DX12)
            {
                EXPECT_TRUE(HasDXILContainerHeader(result.bytecode))
                    << shaderCase.label << " did not produce a DXIL container";
            }
            else if (backend == RVX::RHIBackendType::Vulkan)
            {
                EXPECT_TRUE(HasSPIRVHeader(result.bytecode))
                    << shaderCase.label << " did not produce SPIR-V";
            }

            if (shaderCase.requiresTexCoord1)
            {
                EXPECT_TRUE(HasVertexInput(result, "TEXCOORD", 1))
                    << shaderCase.label
                    << " lost the authored UV1 / vertex-slot-7 contract";
            }

            if (shaderCase.requiredResource != nullptr)
            {
                EXPECT_TRUE(HasResourceBinding(result, shaderCase.requiredResource))
                    << shaderCase.label << " did not retain the expected "
                    << shaderCase.requiredResource << " permutation resource";
            }
        }

        // Keep compatibility-backend exclusions explicit and measurable. A
        // GPU-scene permutation is not silently replaced by a direct shader.
        EXPECT_EQ(compiledCaseCount, expectedCaseCount);
    }

    constexpr std::array<const char*, 4> GFX19_SSR_ENTRY_POINTS = {
        "PSHiZBase",
        "PSHiZReduce",
        "PSTrace",
        "PSResolve",
    };

    void VerifyGFX19SSRShaderMatrix(
        RVX::IShaderCompiler& compiler,
        RVX::RHIBackendType backend)
    {
        const fs::path shaderPath =
            fs::path(RVX_SOURCE_DIR) / "Source" / "Runtime" / "Render" /
            "Shaders" / "Reflection" / "HiZScreenSpaceReflection.hlsl";
        ASSERT_TRUE(fs::exists(shaderPath))
            << "Missing GFX19 SSR shader: " << shaderPath.string();
        const std::string source = ReadTextFile(shaderPath);
        ASSERT_FALSE(source.empty())
            << "Failed to read GFX19 SSR shader: " << shaderPath.string();
        // Keep A3's bandwidth win and fail-closed edge handling explicit.
        // The native qualification proves rendered behavior; these source
        // checks prevent a future shader rewrite from silently replacing the
        // guided resolve with nearest-neighbor sampling or a fifth pass.
        EXPECT_NE(source.find("RVX_SSR_FLAG_HALF_RESOLUTION_TRACE"),
                  std::string::npos);
        EXPECT_NE(source.find("output.radiance.a = receiverViewDepth;"),
                  std::string::npos);
        EXPECT_NE(source.find("RVX_ResolveScreenSpaceSample"),
                  std::string::npos);
        EXPECT_NE(source.find("RVX_ReconstructNormal(candidateUV)"),
                  std::string::npos);
        EXPECT_NE(source.find("guideWeight * candidateConfidence"),
                  std::string::npos);
        EXPECT_NE(source.find("hitWeightSum / guideWeightSum"),
                  std::string::npos);
        EXPECT_EQ(source.find("PSUpscale"), std::string::npos);
        const std::string shaderPathString = shaderPath.string();

        for (const char* const entryPoint : GFX19_SSR_ENTRY_POINTS)
        {
            SCOPED_TRACE(
                std::string("GFX19 SSR ") + entryPoint + " backend " +
                std::to_string(static_cast<RVX::uint32>(backend)));
            RVX::ShaderCompileOptions options;
            options.stage = RVX::RHIShaderStage::Pixel;
            options.entryPoint = entryPoint;
            options.sourceCode = source.c_str();
            options.sourcePath = shaderPathString.c_str();
            options.targetBackend = backend;
            options.enableOptimization = false;

            const RVX::ShaderCompileSupport support =
                compiler.QuerySupport(options);
            ASSERT_TRUE(support.IsSupported()) << support.reason;

            const RVX::ShaderCompileResult result = compiler.Compile(options);
            ASSERT_TRUE(result.success) << result.errorMessage;
            ASSERT_TRUE(result.reflection.valid);
            ASSERT_FALSE(result.bytecode.empty());
            if (backend == RVX::RHIBackendType::DX12)
            {
                EXPECT_TRUE(HasDXILContainerHeader(result.bytecode));
            }
            else if (backend == RVX::RHIBackendType::Vulkan)
            {
                EXPECT_TRUE(HasSPIRVHeader(result.bytecode));
            }

            const auto findResource = [&result](const char* name)
            {
                return std::find_if(
                    result.reflection.resources.begin(),
                    result.reflection.resources.end(),
                    [name](const RVX::ShaderReflection::ResourceBinding& resource)
                    {
                        return resource.name == name;
                    });
            };
            const auto expectSampledTexture =
                [&findResource, &result](const char* name,
                                         RVX::uint32 binding)
            {
                const auto resource = findResource(name);
                ASSERT_NE(resource, result.reflection.resources.end());
                EXPECT_EQ(resource->set, 0u);
                EXPECT_EQ(resource->binding, binding);
                EXPECT_EQ(resource->type,
                          RVX::RHIBindingType::SampledTexture);
                EXPECT_EQ(resource->count, 1u);
            };
            const std::string_view entry(entryPoint);
            if (entry == "PSTrace")
            {
                expectSampledTexture("SceneColor", 1u);
                expectSampledTexture("StageSource", 2u);
                expectSampledTexture("NormalRoughness", 3u);
                expectSampledTexture("HiZPyramid", 4u);
            }
            // PSResolve is the ABI owner of the fixed-capacity local-probe
            // array, guided-upscale inputs, and materialized reflection
            // surfaces. Check compiled reflection, rather than source text,
            // so register drift cannot hide behind a stale descriptor layout.
            if (entry != "PSResolve")
            {
                continue;
            }
            expectSampledTexture("StageSource", 2u);
            expectSampledTexture("NormalRoughness", 3u);
            expectSampledTexture("RawReflection", 5u);
            expectSampledTexture("ReflectionConfidence", 6u);
            const auto localProbes = findResource("LocalProbes");
            ASSERT_NE(localProbes, result.reflection.resources.end());
            EXPECT_EQ(localProbes->set, 0u);
            EXPECT_EQ(localProbes->binding, 7u);
            EXPECT_EQ(localProbes->type, RVX::RHIBindingType::SampledTexture);
            EXPECT_EQ(localProbes->count, 8u);
            const auto logical = RVX::BuildRHIShaderInterface(
                RVX::RHIShaderStage::Pixel, result.reflection);
            const auto probes = std::find_if(logical.bindings.begin(), logical.bindings.end(),
                [](const auto& b) { return b.set == 0 && b.binding == 7; });
            ASSERT_NE(probes, logical.bindings.end());
            EXPECT_EQ(probes->count, 8u);
            EXPECT_EQ(probes->type, RVX::RHIBindingType::SampledTexture);
            EXPECT_EQ(std::count_if(logical.bindings.begin(), logical.bindings.end(),
                [](const auto& b) { return b.set == 0 && b.binding >= 7 && b.binding < 15; }), 1);

            const auto baseIndirectSpecular = findResource("BaseIndirectSpecular");
            ASSERT_NE(baseIndirectSpecular, result.reflection.resources.end());
            EXPECT_EQ(baseIndirectSpecular->set, 0u);
            EXPECT_EQ(baseIndirectSpecular->binding, 15u);
            EXPECT_EQ(baseIndirectSpecular->type, RVX::RHIBindingType::SampledTexture);
            EXPECT_EQ(baseIndirectSpecular->count, 1u);

            const auto exposureState = findResource("ExposureState");
            ASSERT_NE(exposureState, result.reflection.resources.end());
            EXPECT_EQ(exposureState->set, 0u);
            EXPECT_EQ(exposureState->binding, 16u);
            EXPECT_EQ(exposureState->type, RVX::RHIBindingType::ShaderResourceBuffer);
            EXPECT_EQ(exposureState->count, 1u);

            const auto specularResponse = findResource("SpecularResponse");
            ASSERT_NE(specularResponse, result.reflection.resources.end());
            EXPECT_EQ(specularResponse->set, 0u);
            EXPECT_EQ(specularResponse->binding, 17u);
            EXPECT_EQ(specularResponse->type, RVX::RHIBindingType::SampledTexture);
            EXPECT_EQ(specularResponse->count, 1u);

            const auto sampler = findResource("LinearClampSampler");
            ASSERT_NE(sampler, result.reflection.resources.end());
            EXPECT_EQ(sampler->set, 0u);
            EXPECT_EQ(sampler->binding, 19u);
            EXPECT_EQ(sampler->type, RVX::RHIBindingType::Sampler);
            EXPECT_EQ(sampler->count, 1u);
        }
    }

    void VerifyGFX22WeightedBlendedOITShaderMatrix(
        RVX::IShaderCompiler& compiler,
        RVX::RHIBackendType backend)
    {
        struct ShaderCase
        {
            const char* asset;
            RVX::RHIShaderStage stage;
            const char* entry;
            bool fullscreenPermutation = false;
        };
        constexpr std::array cases = {
            ShaderCase{"DefaultLit.hlsl", RVX::RHIShaderStage::Pixel,
                       "PSWeightedBlendedOIT", false},
            ShaderCase{"Particle/ParticleBillboard.hlsl",
                       RVX::RHIShaderStage::Pixel,
                       "PSWeightedBlendedOIT", true},
            ShaderCase{"Translucency/WeightedBlendedOITComposite.hlsl",
                       RVX::RHIShaderStage::Vertex, "VSMain", true},
            ShaderCase{"Translucency/WeightedBlendedOITComposite.hlsl",
                       RVX::RHIShaderStage::Pixel, "PSMain", true},
        };
        const fs::path shaderDirectory =
            fs::path(RVX_SOURCE_DIR) / "Source" / "Runtime" / "Render" /
            "Shaders";

        for (const ShaderCase& shaderCase : cases)
        {
            const fs::path shaderPath = shaderDirectory / shaderCase.asset;
            SCOPED_TRACE(
                std::string("GFX22 WBOIT ") + shaderCase.asset + ":" +
                shaderCase.entry + " backend " +
                std::to_string(static_cast<RVX::uint32>(backend)));
            ASSERT_TRUE(fs::exists(shaderPath)) << shaderPath.string();
            const std::string source = ReadTextFile(shaderPath);
            ASSERT_FALSE(source.empty()) << shaderPath.string();
            const std::string shaderPathString = shaderPath.string();

            RVX::ShaderCompileOptions options;
            options.stage = shaderCase.stage;
            options.entryPoint = shaderCase.entry;
            options.sourceCode = source.c_str();
            options.sourcePath = shaderPathString.c_str();
            options.targetBackend = backend;
            options.enableOptimization = false;
            if (shaderCase.fullscreenPermutation)
            {
                options.defines.push_back(
                    {"RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y", backend == RVX::RHIBackendType::Vulkan ? "1" : "0"});
            }

            const RVX::ShaderCompileSupport support =
                compiler.QuerySupport(options);
            ASSERT_TRUE(support.IsSupported()) << support.reason;
            const RVX::ShaderCompileResult result = compiler.Compile(options);
            ASSERT_TRUE(result.success) << result.errorMessage;
            ASSERT_TRUE(result.reflection.valid);
            ASSERT_FALSE(result.bytecode.empty());
            EXPECT_TRUE(HasTrackedInclude(result, "WeightedBlendedOIT.hlsli"));
            if (backend == RVX::RHIBackendType::DX12)
            {
                EXPECT_TRUE(HasDXILContainerHeader(result.bytecode));
            }
            else if (backend == RVX::RHIBackendType::Vulkan)
            {
                EXPECT_TRUE(HasSPIRVHeader(result.bytecode));
            }

            if (std::string_view(shaderCase.asset) !=
                    "Translucency/WeightedBlendedOITComposite.hlsl" ||
                shaderCase.stage != RVX::RHIShaderStage::Pixel)
            {
                continue;
            }
            const auto findResource = [&result](const char* name)
            {
                return std::find_if(
                    result.reflection.resources.begin(),
                    result.reflection.resources.end(),
                    [name](const RVX::ShaderReflection::ResourceBinding& resource)
                    {
                        return resource.name == name;
                    });
            };
            EXPECT_EQ(findResource("SourceSceneHDR"),
                      result.reflection.resources.end());
            for (const auto [name, binding] : {
                     std::pair{"OITAccumulation", 0u},
                     std::pair{"OITRevealage", 1u}})
            {
                const auto resource = findResource(name);
                ASSERT_NE(resource, result.reflection.resources.end()) << name;
                EXPECT_EQ(resource->set, 0u) << name;
                EXPECT_EQ(resource->binding, binding) << name;
                EXPECT_EQ(resource->type, RVX::RHIBindingType::SampledTexture)
                    << name;
                EXPECT_EQ(resource->count, 1u) << name;
            }
        }
    }

    void VerifyProjectionShaders(RVX::IShaderCompiler& compiler, RVX::RHIBackendType backend)
    {
        // The SPIR-V path is also the source for translated backends. Check
        // the actual PS entries, with the same fullscreen convention as the
        // renderer. Native motion tests independently inspect their pixels.
        struct ProjectionCase
        {
            const char* entry;
            bool camera;
        };
        constexpr std::array<ProjectionCase, 6> entries{{
            {"PSMain", true}, {"PSSurface", false}, {"PSHorizon", false},
            {"PSBilateralHorizontal", false}, {"PSBilateralVertical", false}, {"PSTemporal", false},
        }};
        const auto root = fs::path(RVX_SOURCE_DIR) / "Source" / "Runtime" / "Render" / "Shaders";
        for (const auto& item : entries)
        {
            SCOPED_TRACE(item.entry);
            const auto path = root / (item.camera ? "PostProcess/CameraVelocity.hlsl" : "Lighting/GTAO.hlsl");
            const std::string name = path.string();
            const std::string source = ReadTextFile(path);
            ASSERT_FALSE(source.empty()) << name;
            RVX::ShaderCompileOptions options;
            options.stage = RVX::RHIShaderStage::Pixel;
            options.entryPoint = item.entry;
            options.sourcePath = name.c_str();
            options.sourceCode = source.c_str();
            options.targetBackend = backend;
            options.enableOptimization = true;
            if (!item.camera)
            {
                options.defines.push_back(
                    {"RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y", backend == RVX::RHIBackendType::Vulkan ? "1" : "0"});
            }
            const auto support = compiler.QuerySupport(options);
            ASSERT_TRUE(support.IsSupported()) << support.reason;
            const auto result = compiler.Compile(options);
            ASSERT_TRUE(result.success) << result.errorMessage;
            ASSERT_TRUE(result.reflection.valid);
            ASSERT_FALSE(result.bytecode.empty());
            if (backend == RVX::RHIBackendType::DX12)
                EXPECT_TRUE(HasDXILContainerHeader(result.bytecode));
            else if (backend == RVX::RHIBackendType::Vulkan)
                EXPECT_TRUE(HasSPIRVHeader(result.bytecode));
            const auto& outputs = result.reflection.outputs;
            ASSERT_EQ(outputs.size(), 1u);
            EXPECT_EQ(outputs[0].location, 0u);
            EXPECT_EQ(outputs[0].format, item.camera ? RVX::RHIFormat::RG32_FLOAT : RVX::RHIFormat::R32_FLOAT);
            const auto& bindings = result.reflection.resources;
            const auto requireSlot = [&](RVX::uint32 slot, RVX::RHIBindingType type)
            {
                const auto sameSlot = [slot](const auto& binding)
                {
                    return binding.set == 0u && binding.binding == slot;
                };
                ASSERT_EQ(std::count_if(bindings.begin(), bindings.end(), sameSlot), 1)
                    << "Missing or ambiguous slot " << slot;
                const auto found = std::find_if(bindings.begin(), bindings.end(), sameSlot);
                EXPECT_EQ(found->type, type) << slot;
                EXPECT_EQ(found->count, 1u) << slot;
            };
            requireSlot(0u, RVX::RHIBindingType::UniformBuffer);
            requireSlot(1u, RVX::RHIBindingType::SampledTexture);
            const std::string_view entry = item.entry;
            if (item.camera || entry == "PSSurface")
                continue;

            requireSlot(2u, RVX::RHIBindingType::SampledTexture);
            requireSlot(3u, RVX::RHIBindingType::SampledTexture);
            if (entry == "PSTemporal")
            {
                requireSlot(4u, RVX::RHIBindingType::SampledTexture);
                requireSlot(5u, RVX::RHIBindingType::SampledTexture);
                requireSlot(6u, RVX::RHIBindingType::SampledTexture);
            }
            if (entry != "PSHorizon")
                requireSlot(7u, RVX::RHIBindingType::Sampler);
        }
    }

    void VerifyGFX24TAAShaderMatrix(
        RVX::IShaderCompiler& compiler,
        RVX::RHIBackendType backend)
    {
        constexpr std::array<const char*, 1> entryPoints = {
            "PSResolve",
        };
        const fs::path shaderPath =
            fs::path(RVX_SOURCE_DIR) / "Source" / "Runtime" / "Render" /
            "Shaders" / "PostProcess" / "TAA.hlsl";
        ASSERT_TRUE(fs::exists(shaderPath)) << shaderPath.string();
        const std::string source = ReadTextFile(shaderPath);
        ASSERT_FALSE(source.empty()) << shaderPath.string();
        const std::string shaderPathString = shaderPath.string();

        for (const char* const entryPoint : entryPoints)
        {
            SCOPED_TRACE(
                std::string("GFX24 TAA ") + entryPoint + " backend " +
                std::to_string(static_cast<RVX::uint32>(backend)));

            RVX::ShaderCompileOptions options;
            options.stage = RVX::RHIShaderStage::Pixel;
            options.entryPoint = entryPoint;
            options.sourceCode = source.c_str();
            options.sourcePath = shaderPathString.c_str();
            options.targetBackend = backend;
            options.enableOptimization = false;
            options.defines.push_back(
                {"RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y", backend == RVX::RHIBackendType::Vulkan ? "1" : "0"});

            const RVX::ShaderCompileSupport support =
                compiler.QuerySupport(options);
            ASSERT_TRUE(support.IsSupported()) << support.reason;
            const RVX::ShaderCompileResult result = compiler.Compile(options);
            ASSERT_TRUE(result.success) << result.errorMessage;
            ASSERT_TRUE(result.reflection.valid);
            ASSERT_FALSE(result.bytecode.empty());
            EXPECT_TRUE(HasTrackedInclude(result, "FullscreenTriangle.hlsli"));
            EXPECT_TRUE(HasTrackedInclude(result, "Exposure.hlsli"));
            if (backend == RVX::RHIBackendType::DX12)
            {
                EXPECT_TRUE(HasDXILContainerHeader(result.bytecode));
            }
            else if (backend == RVX::RHIBackendType::Vulkan)
            {
                EXPECT_TRUE(HasSPIRVHeader(result.bytecode));
            }

            const auto findResource = [&result](const char* name)
            {
                return std::find_if(
                    result.reflection.resources.begin(),
                    result.reflection.resources.end(),
                    [name](const RVX::ShaderReflection::ResourceBinding& resource)
                    {
                        return resource.name == name;
                    });
            };
            const auto expectResource = [&result, &findResource](
                                            const char* name,
                                            RVX::uint32 binding,
                                            RVX::RHIBindingType type)
            {
                const auto resource = findResource(name);
                ASSERT_NE(resource, result.reflection.resources.end()) << name;
                EXPECT_EQ(resource->set, 0u) << name;
                EXPECT_EQ(resource->binding, binding) << name;
                EXPECT_EQ(resource->type, type) << name;
                EXPECT_EQ(resource->count, 1u) << name;
            };

            expectResource(
                "CurrentColor", 1u, RVX::RHIBindingType::SampledTexture);
            expectResource(
                "CurrentDepth", 3u, RVX::RHIBindingType::SampledTexture);
            expectResource(
                "LinearClampSampler", 7u, RVX::RHIBindingType::Sampler);

            expectResource(
                "TAAConstants", 0u, RVX::RHIBindingType::UniformBuffer);
            expectResource(
                "HistoryColor", 2u, RVX::RHIBindingType::SampledTexture);
            expectResource(
                "HistoryDepth", 4u, RVX::RHIBindingType::SampledTexture);
            expectResource(
                "Velocity", 5u, RVX::RHIBindingType::SampledTexture);
            expectResource(
                "ReactiveMask", 6u, RVX::RHIBindingType::SampledTexture);
            expectResource(
                "ExposureState", 8u,
                RVX::RHIBindingType::ShaderResourceBuffer);

            constexpr std::array<RVX::RHIFormat, 3> expectedOutputFormats = {
                RVX::RHIFormat::RGBA32_FLOAT,
                RVX::RHIFormat::RGBA32_FLOAT,
                RVX::RHIFormat::R32_FLOAT,
            };
            ASSERT_EQ(result.reflection.outputs.size(),
                      expectedOutputFormats.size());
            for (RVX::uint32 location = 0;
                 location < expectedOutputFormats.size();
                 ++location)
            {
                const auto output = std::find_if(
                    result.reflection.outputs.begin(),
                    result.reflection.outputs.end(),
                    [location](
                        const RVX::ShaderReflection::InputAttribute& attribute)
                    {
                        return attribute.location == location;
                    });
                ASSERT_NE(output, result.reflection.outputs.end()) << location;
                EXPECT_EQ(output->format, expectedOutputFormats[location])
                    << location;
            }
        }
    }

    void VerifyOpaqueSceneColorPyramidShaderMatrix(
        RVX::IShaderCompiler& compiler,
        RVX::RHIBackendType backend)
    {
        const fs::path shaderPath =
            fs::path(RVX_SOURCE_DIR) / "Source" / "Runtime" / "Render" /
            "Shaders" / "PostProcess" / "OpaqueSceneColorPyramid.hlsl";
        ASSERT_TRUE(fs::exists(shaderPath)) << shaderPath.string();
        const std::string source = ReadTextFile(shaderPath);
        ASSERT_FALSE(source.empty()) << shaderPath.string();
        const std::string shaderPathString = shaderPath.string();

        for (const auto [stage, entryPoint] : {
                 std::pair{RVX::RHIShaderStage::Vertex,
                           std::string_view{"VSMain"}},
                 std::pair{RVX::RHIShaderStage::Pixel,
                           std::string_view{"PSMain"}}})
        {
            SCOPED_TRACE(
                std::string("OpaqueSceneColorPyramid ") +
                std::string(entryPoint) + " backend " +
                std::to_string(static_cast<RVX::uint32>(backend)));
            RVX::ShaderCompileOptions options;
            options.stage = stage;
            options.entryPoint = entryPoint.data();
            options.sourceCode = source.c_str();
            options.sourcePath = shaderPathString.c_str();
            options.targetBackend = backend;
            options.enableOptimization = false;
            options.defines.push_back(
                {"RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y", backend == RVX::RHIBackendType::Vulkan ? "1" : "0"});

            const RVX::ShaderCompileSupport support =
                compiler.QuerySupport(options);
            ASSERT_TRUE(support.IsSupported()) << support.reason;
            const RVX::ShaderCompileResult result = compiler.Compile(options);
            ASSERT_TRUE(result.success) << result.errorMessage;
            ASSERT_TRUE(result.reflection.valid);
            ASSERT_FALSE(result.bytecode.empty());
            EXPECT_TRUE(HasTrackedInclude(result, "FullscreenTriangle.hlsli"));
            if (backend == RVX::RHIBackendType::DX12)
            {
                EXPECT_TRUE(HasDXILContainerHeader(result.bytecode));
            }
            else if (backend == RVX::RHIBackendType::Vulkan)
            {
                EXPECT_TRUE(HasSPIRVHeader(result.bytecode));
            }

            if (stage != RVX::RHIShaderStage::Pixel)
            {
                continue;
            }
            const auto findResource = [&result](const char* name)
            {
                return std::find_if(
                    result.reflection.resources.begin(),
                    result.reflection.resources.end(),
                    [name](
                        const RVX::ShaderReflection::ResourceBinding& resource)
                    {
                        return resource.name == name;
                    });
            };
            const auto expectResource = [&result, &findResource](
                                            const char* name,
                                            RVX::uint32 binding,
                                            RVX::RHIBindingType type)
            {
                const auto resource = findResource(name);
                ASSERT_NE(resource, result.reflection.resources.end()) << name;
                EXPECT_EQ(resource->set, 0u) << name;
                EXPECT_EQ(resource->binding, binding) << name;
                EXPECT_EQ(resource->type, type) << name;
                EXPECT_EQ(resource->count, 1u) << name;
            };
            expectResource("OpaqueSceneColorPyramidConstants", 0u,
                           RVX::RHIBindingType::UniformBuffer);
            expectResource("InputSceneColor", 1u,
                           RVX::RHIBindingType::SampledTexture);
            expectResource("LinearClampSampler", 2u,
                           RVX::RHIBindingType::Sampler);
        }
    }

    std::string TestVertexShaderSource()
    {
        return R"(
#include "Common.hlsli"

cbuffer Camera : register(b0, space0)
{
    float4x4 gViewProjection;
};

struct VSInput
{
    float3 position : POSITION;
    float2 texCoord : TEXCOORD1;
    uint4 blendIndices : BLENDINDICES0;
};

struct VSOutput
{
    float4 position : SV_POSITION;
    float2 texCoord : TEXCOORD1;
};

VSOutput main(VSInput input)
{
    VSOutput output;
    float blendOffset = float(input.blendIndices.x) * 0.000001;
    output.position = mul(
        gViewProjection,
        float4(
            input.position + RVX_TEST_OFFSET +
                float3(blendOffset, 0.0, 0.0),
            1.0));
    output.texCoord = input.texCoord;
    return output;
}
)";
    }

    class BlockingEchoCompiler final : public RVX::IShaderCompiler
    {
    public:
        BlockingEchoCompiler(
            std::shared_ptr<std::promise<void>> entered,
            std::shared_future<void> release,
            std::shared_ptr<std::mutex> observedMutex,
            std::shared_ptr<std::vector<std::string>> observedValues)
            : m_entered(std::move(entered))
            , m_release(std::move(release))
            , m_observedMutex(std::move(observedMutex))
            , m_observedValues(std::move(observedValues))
        {
        }

        RVX::ShaderCompileSupport QuerySupport(
            const RVX::ShaderCompileOptions&) const override
        {
            return RVX::ShaderCompileSupport::Supported();
        }

        RVX::ShaderCompileResult Compile(const RVX::ShaderCompileOptions& options) override
        {
            m_entered->set_value();
            m_release.wait();

            std::vector<std::string> values;
            values.emplace_back(options.sourceCode ? options.sourceCode : "");
            values.emplace_back(options.entryPoint ? options.entryPoint : "");
            values.emplace_back(options.sourcePath ? options.sourcePath : "");
            values.emplace_back(options.targetProfile ? options.targetProfile : "");
            values.emplace_back(options.defines.empty() ? "" : options.defines.front().name + "=" + options.defines.front().value);

            {
                std::lock_guard<std::mutex> lock(*m_observedMutex);
                *m_observedValues = values;
            }

            RVX::ShaderCompileResult result;
            result.success = true;
            result.bytecode.assign(values.front().begin(), values.front().end());
            return result;
        }

    private:
        std::shared_ptr<std::promise<void>> m_entered;
        std::shared_future<void> m_release;
        std::shared_ptr<std::mutex> m_observedMutex;
        std::shared_ptr<std::vector<std::string>> m_observedValues;
    };

    class StaticResultCompiler final : public RVX::IShaderCompiler
    {
    public:
        explicit StaticResultCompiler(RVX::ShaderCompileResult result)
            : m_result(std::move(result))
        {
        }

        RVX::ShaderCompileSupport QuerySupport(
            const RVX::ShaderCompileOptions&) const override
        {
            return RVX::ShaderCompileSupport::Supported();
        }

        RVX::ShaderCompileResult Compile(const RVX::ShaderCompileOptions&) override
        {
            return m_result;
        }

    private:
        RVX::ShaderCompileResult m_result;
    };

    class CapturedShader final : public RVX::RHIShader
    {
    public:
        explicit CapturedShader(const RVX::RHIShaderDesc& desc)
            : RHIShader(desc)
            , m_stage(desc.stage)
        {
            if (desc.bytecode && desc.bytecodeSize > 0)
            {
                const auto* bytes = static_cast<const RVX::uint8*>(desc.bytecode);
                m_bytecode.assign(bytes, bytes + desc.bytecodeSize);
            }
            SetDebugName(desc.debugName);
        }

        ~CapturedShader() override
        {
            if (onDestroy)
            {
                onDestroy();
            }
        }

        std::function<void()> onDestroy;

        RVX::RHIShaderStage GetStage() const override { return m_stage; }
        const std::vector<RVX::uint8>& GetBytecode() const override { return m_bytecode; }

    private:
        RVX::RHIShaderStage m_stage = RVX::RHIShaderStage::None;
        std::vector<RVX::uint8> m_bytecode;
    };

    class CapturingDevice final : public RVX::IRHIDevice
    {
    public:
        explicit CapturingDevice(RVX::RHIBackendType backend)
            : m_backend(backend)
        {
        }

        std::function<void()> beforeShaderCreation;
        std::function<void()> onShaderDestroy;

        RVX::RHIShaderRef CreateShader(const RVX::RHIShaderDesc& desc) override
        {
            if (beforeShaderCreation)
            {
                beforeShaderCreation();
            }
            createShaderCalls++;
            if (desc.bytecode && desc.bytecodeSize > 0)
            {
                lastShaderSource.assign(static_cast<const char*>(desc.bytecode), static_cast<size_t>(desc.bytecodeSize));
            }
            auto shader = RVX::MakeRef<CapturedShader>(desc);
            shader->onDestroy = onShaderDestroy;
            return shader;
        }

        RVX::RHIBufferRef CreateBuffer(const RVX::RHIBufferDesc&) override { return {}; }
        RVX::RHITextureRef CreateTexture(const RVX::RHITextureDesc&) override { return {}; }
        RVX::RHITextureViewRef CreateTextureView(RVX::RHITexture*, const RVX::RHITextureViewDesc&) override { return {}; }
        RVX::RHISamplerRef CreateSampler(const RVX::RHISamplerDesc&) override { return {}; }
        RVX::RHIHeapRef CreateHeap(const RVX::RHIHeapDesc&) override { return {}; }
        RVX::RHITextureRef CreatePlacedTexture(RVX::RHIHeap*, RVX::uint64, const RVX::RHITextureDesc&) override { return {}; }
        RVX::RHIBufferRef CreatePlacedBuffer(RVX::RHIHeap*, RVX::uint64, const RVX::RHIBufferDesc&) override { return {}; }
        MemoryRequirements GetTextureMemoryRequirements(const RVX::RHITextureDesc&) override { return {}; }
        MemoryRequirements GetBufferMemoryRequirements(const RVX::RHIBufferDesc&) override { return {}; }
        RVX::RHIDescriptorSetLayoutRef CreateDescriptorSetLayout(const RVX::RHIDescriptorSetLayoutDesc&) override { return {}; }
        RVX::RHIPipelineLayoutRef CreatePipelineLayout(const RVX::RHIPipelineLayoutDesc&) override { return {}; }
        RVX::RHIPipelineRef CreateGraphicsPipeline(const RVX::RHIGraphicsPipelineDesc&) override { return {}; }
        RVX::RHIPipelineRef CreateComputePipeline(const RVX::RHIComputePipelineDesc&) override { return {}; }
        RVX::RHIDescriptorSetRef CreateDescriptorSet(const RVX::RHIDescriptorSetDesc&) override { return {}; }
        RVX::RHIQueryPoolRef CreateQueryPool(const RVX::RHIQueryPoolDesc&) override { return {}; }
        RVX::RHICommandContextRef CreateCommandContext(RVX::RHICommandQueueType) override { return {}; }
        RVX::uint64 SubmitCommandContext(RVX::RHICommandContext*, RVX::RHIFence*) override { return 0; }
        RVX::uint64 SubmitCommandContexts(std::span<RVX::RHICommandContext* const>, RVX::RHIFence*) override { return 0; }
        RVX::RHISwapChainRef CreateSwapChain(const RVX::RHISwapChainDesc&) override { return {}; }
        RVX::RHIFenceRef CreateFence(RVX::uint64) override { return {}; }
        void WaitForFence(RVX::RHIFence*, RVX::uint64) override {}
        void WaitIdle() override {}
        void BeginFrame() override {}
        void EndFrame() override {}
        RVX::uint32 GetCurrentFrameIndex() const override { return 0; }
        RVX::RHIStagingBufferRef CreateStagingBuffer(const RVX::RHIStagingBufferDesc&) override { return {}; }
        RVX::RHIRingBufferRef CreateRingBuffer(const RVX::RHIRingBufferDesc&) override { return {}; }
        RVX::RHIMemoryStats GetMemoryStats() const override { return {}; }
        void BeginResourceGroup(const char*) override {}
        void EndResourceGroup() override {}
        const RVX::RHICapabilities& GetCapabilities() const override { return m_capabilities; }
        RVX::RHIBackendType GetBackendType() const override { return m_backend; }

        RVX::uint32 createShaderCalls = 0;
        std::string lastShaderSource;

    private:
        RVX::RHIBackendType m_backend = RVX::RHIBackendType::None;
        RVX::RHICapabilities m_capabilities;
    };
}

TEST_F(ShaderCompilerValidationFixture, InvalidCompileOptionsReturnVisibleFailure)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);

    RVX::ShaderCompileOptions options;
    options.sourceCode = nullptr;
    options.entryPoint = "main";

    RVX::ShaderCompileResult result = compiler->Compile(options);
    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.errorMessage.empty());
}

#if RVX_ENABLE_DX12 || RVX_ENABLE_VULKAN
TEST_F(ShaderCompilerValidationFixture, TransmissionFootprintCompilesAcrossEnabledBackends)
{
    TempDirectory temp("rvx_transmission_footprint_compile");
    const fs::path includePath = fs::path(RVX_SOURCE_DIR) /
        "Source/Runtime/Render/Shaders/Translucency/TransmissionFootprint.hlsli";
    ASSERT_TRUE(fs::is_regular_file(includePath));
    const std::string source = "#include \"" + includePath.generic_string() + "\"\n" + R"(
Texture2D<float> DepthSource : register(t1, space0);
Texture2D<float> DepthPyramid : register(t6, space0);
float4 main(float4 position : SV_POSITION) : SV_TARGET
{
    float2 uv = saturate(position.xy / float2(33.0f, 17.0f));
    float reduced = RVXReduceTransmissionDepth(
        DepthSource, uv, position.x < 8.0f, position.y < 4.0f, false);
    float guarded = RVXSampleTransmissionDepthPyramid(DepthPyramid, uv, position.z + 1.25f);
    return float4(reduced, guarded, 0.0f, 1.0f);
}
)";
    const fs::path productionPath = includePath.parent_path() / "TransmissionDepthPyramid.hlsl";
    const std::string productionSource = ReadTextFile(productionPath);
    const std::string productionPathString = productionPath.string();
    ASSERT_FALSE(productionSource.empty());
    const fs::path path = temp.Path() / "Footprint.hlsl";
    WriteTextFile(path, source);
    const std::string pathString = path.string();
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);
    std::vector<RVX::RHIBackendType> backends;
#if RVX_ENABLE_DX12
    backends.push_back(RVX::RHIBackendType::DX12);
#endif
#if RVX_ENABLE_VULKAN
    backends.push_back(RVX::RHIBackendType::Vulkan);
#endif
    ASSERT_FALSE(backends.empty());
    for (const auto backend : backends)
    {
        RVX::ShaderCompileOptions options;
        options.stage = RVX::RHIShaderStage::Pixel;
        options.entryPoint = "main";
        options.sourceCode = source.c_str();
        options.sourcePath = pathString.c_str();
        options.targetBackend = backend;
        options.enableOptimization = false;
        const auto support = compiler->QuerySupport(options);
        ASSERT_TRUE(support.IsSupported()) << support.reason;
        const auto result = compiler->Compile(options);
        EXPECT_TRUE(result.success) << static_cast<int>(backend) << ": " << result.errorMessage;
        options.entryPoint = "PSMain";
        options.sourceCode = productionSource.c_str();
        options.sourcePath = productionPathString.c_str();
        const auto productionResult = compiler->Compile(options);
        EXPECT_TRUE(productionResult.success)
            << static_cast<int>(backend) << ": " << productionResult.errorMessage;
    }
}
#endif

TEST_F(ShaderCompilerValidationFixture, TransparentTemporalRasterCompilesAcrossEnabledBackends)
{
    const fs::path rawPath = fs::path(RVX_SOURCE_DIR) /
        "Source/Runtime/Render/Shaders/PostProcess/TransparentTemporalResolve.hlsl";
    const std::string rawSource = ReadTextFile(rawPath);
    const std::string rawPathString = rawPath.string();
    ASSERT_FALSE(rawSource.empty());
    const fs::path path = fs::path(RVX_SOURCE_DIR) /
        "Source/Runtime/Render/Shaders/Translucency/TransparentTemporalRaster.hlsl";
    const std::string source = ReadTextFile(path);
    const std::string pathString = path.string();
    ASSERT_FALSE(source.empty());
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);
    std::vector<RVX::RHIBackendType> backends;
#if RVX_ENABLE_DX12
    backends.push_back(RVX::RHIBackendType::DX12);
#endif
#if RVX_ENABLE_VULKAN
    backends.push_back(RVX::RHIBackendType::Vulkan);
#endif
    ASSERT_FALSE(backends.empty());
    for (const auto backend : backends)
    {
        for (const char* entry : {"VSRigid", "VSSkinned", "PSSorted", "PSWeighted"})
        {
            SCOPED_TRACE(static_cast<int>(backend));
            SCOPED_TRACE(entry);
            RVX::ShaderCompileOptions options;
            options.stage = entry[0] == 'V' ? RVX::RHIShaderStage::Vertex : RVX::RHIShaderStage::Pixel;
            options.entryPoint = entry;
            options.sourceCode = source.c_str();
            options.sourcePath = pathString.c_str();
            options.targetBackend = backend;
            const auto support = compiler->QuerySupport(options);
            ASSERT_TRUE(support.IsSupported()) << support.reason;
            const auto result = compiler->Compile(options);
            EXPECT_TRUE(result.success) << result.errorMessage;
        }
        RVX::ShaderCompileOptions rawOptions;
        rawOptions.stage = RVX::RHIShaderStage::Pixel;
        rawOptions.entryPoint = "PSRaw";
        rawOptions.sourceCode = rawSource.c_str();
        rawOptions.sourcePath = rawPathString.c_str();
        rawOptions.targetBackend = backend;
        const auto rawResult = compiler->Compile(rawOptions);
        EXPECT_TRUE(rawResult.success) << static_cast<int>(backend) << ": " << rawResult.errorMessage;
    }
}

TEST_F(ShaderCompilerValidationFixture, QuerySupportProvidesStructuredFailureForUnsupportedBackend)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);

    const std::string source = "float4 main() : SV_Target { return 1.0; }";
    RVX::ShaderCompileOptions options;
    options.stage = RVX::RHIShaderStage::Pixel;
    options.sourceCode = source.c_str();
    options.entryPoint = "main";
    options.sourcePath = "UnsupportedBackend.hlsl";
    options.targetBackend = RVX::RHIBackendType::None;

    const RVX::ShaderCompileSupport support = compiler->QuerySupport(options);
    EXPECT_FALSE(support.IsSupported());
    EXPECT_NE(support.code, RVX::ShaderCompileSupportCode::Supported);
    EXPECT_FALSE(support.reason.empty());

    const RVX::ShaderCompileResult result = compiler->Compile(options);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, support.reason);
}

#if RVX_ENABLE_DX12
TEST_F(ShaderCompilerValidationFixture,
       DX12RayLibraryReflectionSelectsTheRequestedEntryPoint)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);

    const std::string source = R"(
RWTexture2D<float4> Output : register(u0, space2);

[shader("raygeneration")]
void RayGen()
{
    Output[DispatchRaysIndex().xy] = float4(1.0, 0.5, 0.25, 1.0);
}
)";
    RVX::ShaderCompileOptions options;
    options.stage = RVX::RHIShaderStage::RayGeneration;
    options.sourceCode = source.c_str();
    options.entryPoint = "RayGen";
    options.sourcePath = "RayLibraryReflection.hlsl";
    options.targetProfile = "lib_6_3";
    options.targetBackend = RVX::RHIBackendType::DX12;

    const RVX::ShaderCompileResult result = compiler->Compile(options);
    ASSERT_TRUE(result.success) << result.errorMessage;
    ASSERT_TRUE(result.reflection.valid);
    const auto output = std::find_if(
        result.reflection.resources.begin(),
        result.reflection.resources.end(),
        [](const RVX::ShaderReflection::ResourceBinding& resource)
        {
            return resource.name == "Output";
        });
    ASSERT_NE(output, result.reflection.resources.end());
    EXPECT_EQ(output->set, 2u);
    EXPECT_EQ(output->binding, 0u);
    EXPECT_EQ(output->count, 1u);
    EXPECT_EQ(output->type, RVX::RHIBindingType::StorageTexture);
}

TEST_F(ShaderCompilerValidationFixture, DiffuseGIRayLibraryCompilesStrictMaterialTransport)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);
    const fs::path path = fs::path(RVX_SOURCE_DIR) /
        "Source/Runtime/Render/Shaders/RayTracing/RayTracedDiffuseGI.hlsl";
    const auto source = ReadTextFile(path);
    const auto pathText = path.string();
    ASSERT_FALSE(source.empty());
    const std::array<std::pair<RVX::RHIShaderStage,const char*>,4> stages{{
        {RVX::RHIShaderStage::RayGeneration,"DiffuseGIRayGen"},
        {RVX::RHIShaderStage::Miss,"DiffuseGIMiss"},
        {RVX::RHIShaderStage::AnyHit,"DiffuseGIAnyHit"},
        {RVX::RHIShaderStage::ClosestHit,"DiffuseGIClosestHit"}}};
    for (const auto& [stage,entry] : stages)
    {
        SCOPED_TRACE(entry);
        RVX::ShaderCompileOptions options;
        options.stage=stage; options.entryPoint=entry;
        options.sourceCode=source.c_str(); options.sourcePath=pathText.c_str();
        options.targetBackend=RVX::RHIBackendType::DX12;
        options.targetProfile="lib_6_3";
        const auto result=compiler->Compile(options);
        ASSERT_TRUE(result.success) << result.errorMessage;
        EXPECT_TRUE(result.reflection.valid);
    }
}
#endif

TEST_F(ShaderCompilerValidationFixture, ShaderManagerUsesInjectedCompiler)
{
    RVX::ShaderCompileResult injectedResult;
    injectedResult.success = true;
    injectedResult.bytecode = {'R', 'V', 'X'};
    injectedResult.reflection.valid = true;
    injectedResult.reflection.resources.push_back(
        {"InjectedConstants", 0, 0, RVX::RHIBindingType::UniformBuffer, 1});
    injectedResult.reflection.inputs.push_back(
        {"POSITION", 0, 0, RVX::RHIFormat::RGB32_FLOAT, false});

    TempDirectory temp("rvx_shader_manager_injection");
    RVX::ShaderManagerConfig config;
    config.cacheDirectory = temp.Path() / "Cache";
    config.enableMemoryCache = false;
    config.enableDiskCache = false;

    RVX::ShaderManager manager(
        config,
        std::make_unique<StaticResultCompiler>(std::move(injectedResult)));
    CapturingDevice device(RVX::RHIBackendType::DX12);

    RVX::ShaderLoadDesc desc;
    desc.path = "InjectedCompiler.hlsl";
    desc.entryPoint = "main";
    desc.stage = RVX::RHIShaderStage::Vertex;
    desc.backend = RVX::RHIBackendType::DX12;

    const RVX::ShaderLoadResult result = manager.LoadFromSource(
        &device,
        desc,
        "float4 main() : SV_Position { return 0.0; }");

    ASSERT_TRUE(result.compileResult.success)
        << result.compileResult.errorMessage;
    ASSERT_NE(result.shader, nullptr);
    EXPECT_EQ(device.createShaderCalls, 1u);
    EXPECT_EQ(device.lastShaderSource, "RVX");
    ASSERT_TRUE(result.shader->HasInterface());
    EXPECT_EQ(
        result.shader->GetInterface().stage,
        RVX::RHIShaderStage::Vertex);
    ASSERT_EQ(result.shader->GetInterface().inputs.size(), 1u);
    EXPECT_EQ(
        result.shader->GetInterface().inputs.front().semanticName,
        "POSITION");
    EXPECT_EQ(result.shader->GetEntryPoint(), "main");
}

TEST_F(ShaderCompilerValidationFixture, AsyncCompileOwnsOptionStrings)
{
    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    std::future<void> enteredFuture = entered->get_future();
    std::shared_future<void> releaseFuture = release->get_future().share();
    auto observedMutex = std::make_shared<std::mutex>();
    auto observedValues = std::make_shared<std::vector<std::string>>();

    RVX::ShaderCompileService::Config config;
    config.maxConcurrentCompiles = 1;
    auto compiler = std::make_unique<BlockingEchoCompiler>(
        entered,
        releaseFuture,
        observedMutex,
        observedValues);
    RVX::ShaderCompileService service(std::move(compiler), config);

    RVX::CompileHandle handle = RVX::RVX_INVALID_COMPILE_HANDLE;
    {
        std::string source = "original source";
        std::string entryPoint = "main";
        std::string sourcePath = "original.hlsl";
        std::string targetProfile = "vs_6_0";

        RVX::ShaderCompileOptions options;
        options.stage = RVX::RHIShaderStage::Vertex;
        options.sourceCode = source.c_str();
        options.entryPoint = entryPoint.c_str();
        options.sourcePath = sourcePath.c_str();
        options.targetProfile = targetProfile.c_str();
        options.defines.push_back({"RVX_ASYNC_TEST", "1"});

        handle = service.CompileAsync(options);
        ASSERT_EQ(enteredFuture.wait_for(std::chrono::seconds(5)), std::future_status::ready);

        source = "mutated source";
        entryPoint = "changed";
        sourcePath = "changed.hlsl";
        targetProfile = "ps_6_0";
        options.defines.front().value = "2";
    }

    release->set_value();
    RVX::ShaderCompileResult result = service.Wait(handle);
    EXPECT_TRUE(result.success);

    std::lock_guard<std::mutex> lock(*observedMutex);
    ASSERT_EQ(observedValues->size(), 5u);
    EXPECT_EQ((*observedValues)[0], "original source");
    EXPECT_EQ((*observedValues)[1], "main");
    EXPECT_EQ((*observedValues)[2], "original.hlsl");
    EXPECT_EQ((*observedValues)[3], "vs_6_0");
    EXPECT_EQ((*observedValues)[4], "RVX_ASYNC_TEST=1");
}

TEST_F(ShaderCompilerValidationFixture, RepairShaderLoadWaitsForDeviceBeforeReportingCompletion)
{
    using namespace std::chrono_literals;
    TempDirectory temp("rvx_shader_manager_async_creation");
    RVX::ShaderManagerConfig config;
    config.cacheDirectory = temp.Path() / "Cache";
    config.enableMemoryCache = false;
    config.enableDiskCache = false;
    config.maxConcurrentCompiles = 1;
    RVX::ShaderCompileResult compiled;
    compiled.success = true;
    compiled.bytecode = {'R', 'V', 'X'};
    compiled.reflection.valid = true;
    std::promise<void> creating;
    auto inDevice = creating.get_future();
    std::promise<void> release;
    auto gate = release.get_future().share();
    std::promise<bool> received;
    auto callback = received.get_future();
    CapturingDevice device(RVX::RHIBackendType::DX12);
    device.beforeShaderCreation = [&]
    {
        creating.set_value();
        gate.wait_for(5s);
    };
    RVX::ShaderManager manager(config, std::make_unique<StaticResultCompiler>(compiled));
    RVX::ShaderLoadDesc desc;
    desc.entryPoint = "main";
    desc.stage = RVX::RHIShaderStage::Vertex;
    const auto handle = manager.LoadFromSourceAsync(
        &device, desc, "dummy", [&](const RVX::ShaderLoadResult& result)
        {
            received.set_value(result.shader != nullptr);
        });
    const auto status = inDevice.wait_for(5s);
    if (status != std::future_status::ready)
    {
        release.set_value();
        FAIL() << "Device was not entered";
    }
    EXPECT_FALSE(manager.IsLoadComplete(handle));
    std::promise<void> waiting;
    auto waiterStarted = waiting.get_future();
    auto waiter = std::async(std::launch::async, [&]
    {
        waiting.set_value();
        return manager.WaitForLoad(handle);
    });
    EXPECT_EQ(waiterStarted.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(waiter.wait_for(150ms), std::future_status::timeout);
    EXPECT_FALSE(manager.IsLoadComplete(handle));
    release.set_value();
    const auto result = waiter.get();
    EXPECT_TRUE(result.compileResult.success);
    EXPECT_EQ(result.compileResult.bytecode, compiled.bytecode);
    EXPECT_TRUE(manager.IsLoadComplete(handle));
    ASSERT_EQ(callback.wait_for(5s), std::future_status::ready);
    EXPECT_TRUE(callback.get());
}

TEST_F(ShaderCompilerValidationFixture, RepairShaderNoCallbackReleasesBorrowedDeviceBeforeCompletion)
{
    using namespace std::chrono_literals;
    TempDirectory temp("rvx_shader_lifetime");
    RVX::ShaderManagerConfig config;
    config.cacheDirectory = temp.Path() / "Cache";
    config.enableDiskCache = false;
    config.enableMemoryCache = false;
    config.maxConcurrentCompiles = 1;
    RVX::ShaderCompileResult compiled;
    compiled.success = true;
    compiled.bytecode = {'R', 'V', 'X'};
    compiled.reflection.valid = true;
    std::promise<void> destroying;
    auto entered = destroying.get_future();
    std::promise<void> release;
    auto gate = release.get_future().share();
    CapturingDevice device(RVX::RHIBackendType::DX12);
    device.onShaderDestroy = [&]
    {
        destroying.set_value();
        gate.wait_for(5s);
    };
    RVX::ShaderManager manager(config, std::make_unique<StaticResultCompiler>(compiled));
    RVX::ShaderLoadDesc desc;
    desc.entryPoint = "main";
    desc.stage = RVX::RHIShaderStage::Vertex;
    const auto handle = manager.LoadFromSourceAsync(&device, desc, "dummy", {});
    const auto status = entered.wait_for(5s);
    EXPECT_EQ(status, std::future_status::ready);
    EXPECT_FALSE(manager.IsLoadComplete(handle));
    release.set_value();
    EXPECT_TRUE(manager.WaitForLoad(handle).compileResult.success);
    EXPECT_TRUE(manager.IsLoadComplete(handle));
}

TEST_F(ShaderCompilerValidationFixture, RepairShaderShutdownCancelsQueuedWorkBeforeJoining)
{
    using namespace std::chrono_literals;
    auto entered = std::make_shared<std::promise<void>>();
    auto started = entered->get_future();
    std::promise<void> release;
    std::promise<void> retired;
    auto cancelled = retired.get_future();
    std::atomic<bool> callbackRan{false};
    RVX::ShaderCompileService::Config config;
    config.maxConcurrentCompiles = 1;
    auto service = std::make_unique<RVX::ShaderCompileService>(
        std::make_unique<BlockingEchoCompiler>(
            entered, release.get_future().share(), std::make_shared<std::mutex>(),
            std::make_shared<std::vector<std::string>>()),
        config);
    RVX::ShaderCompileOptions options;
    options.sourceCode = "echo";
    service->CompileAsync(options);
    if (started.wait_for(5s) != std::future_status::ready)
    {
        release.set_value();
        FAIL() << "Compiler never started";
    }
    auto owner = std::shared_ptr<void>(nullptr, [&](void*) { retired.set_value(); });
    service->CompileAsync(options, [&, owner](const RVX::ShaderCompileResult&) { callbackRan = true; });
    owner.reset();
    auto stopped = std::async(std::launch::async, [held = std::move(service)]() mutable { held.reset(); });
    EXPECT_EQ(cancelled.wait_for(2s), std::future_status::ready);
    release.set_value();
    stopped.get();
    EXPECT_FALSE(callbackRan.load());
}

TEST_F(ShaderCompilerValidationFixture, RepairShaderConcurrentWaitAndCallbackKeepCompleteResult)
{
    using namespace std::chrono_literals;
    auto entered = std::make_shared<std::promise<void>>();
    auto enteredFuture = entered->get_future();
    std::promise<void> releaseCompile;
    std::promise<void> callbackEntered;
    auto callbackEnteredFuture = callbackEntered.get_future();
    std::promise<void> waiterFinished;
    auto waiterFinishedFuture = waiterFinished.get_future();
    std::promise<bool> callbackResult;
    auto callbackResultFuture = callbackResult.get_future();
    const std::vector<RVX::uint8> expectedBytecode{'e', 'c', 'h', 'o'};
    std::atomic<bool> cancelledCallbackInvoked{false};

    RVX::ShaderCompileService::Config config;
    config.maxConcurrentCompiles = 1;
    RVX::ShaderCompileService service(
        std::make_unique<BlockingEchoCompiler>(
            entered, releaseCompile.get_future().share(), std::make_shared<std::mutex>(),
            std::make_shared<std::vector<std::string>>()),
        config);

    RVX::ShaderCompileOptions options;
    options.sourceCode = "echo";
    const auto handle = service.CompileAsync(options, [&](const RVX::ShaderCompileResult& result)
    {
        callbackEntered.set_value();
        // The timeout lets the old implementation recover and report failure
        // when the callback is invoked with the task mutex held.
        const bool waiterCouldFinish = waiterFinishedFuture.wait_for(2s) == std::future_status::ready;
        callbackResult.set_value(waiterCouldFinish && result.success &&
                                 result.bytecode == expectedBytecode);
    });
    const auto started = enteredFuture.wait_for(5s);
    if (started != std::future_status::ready)
    {
        releaseCompile.set_value();
        FAIL() << "Compile never started";
    }

    const auto pending = service.CompileAsync(options, [&](const RVX::ShaderCompileResult&)
    {
        cancelledCallbackInvoked = true;
    });
    const bool cancelled = service.Cancel(pending);
    auto waiter = std::async(std::launch::async, [&]
    {
        RVX::ShaderCompileResult result;
        if (callbackEnteredFuture.wait_for(5s) == std::future_status::ready)
        {
            EXPECT_EQ(service.GetStatus(handle), RVX::CompileStatus::Completed);
            result = service.Wait(handle);
        }
        waiterFinished.set_value();
        return result;
    });

    releaseCompile.set_value();
    ASSERT_TRUE(cancelled);
    EXPECT_EQ(service.GetStatus(pending), RVX::CompileStatus::Cancelled);
    EXPECT_FALSE(service.Wait(pending).success);
    EXPECT_EQ(service.GetStatistics().cancelledCount, 1u);
    EXPECT_FALSE(cancelledCallbackInvoked.load());

    const auto waited = waiter.get();
    EXPECT_TRUE(waited.success);
    EXPECT_EQ(waited.bytecode, expectedBytecode);
    ASSERT_EQ(callbackResultFuture.wait_for(5s), std::future_status::ready);
    EXPECT_TRUE(callbackResultFuture.get());
    const auto consumed = service.Wait(handle);
    EXPECT_FALSE(consumed.success);
    EXPECT_FALSE(consumed.errorMessage.empty());
    EXPECT_EQ(service.GetStatus(handle), RVX::CompileStatus::Completed);
}

TEST_F(ShaderCompilerValidationFixture, RepairShaderCallbackExceptionDoesNotStopWorkerOrLoseStatistics)
{
    using namespace std::chrono_literals;
    std::promise<void> callbackEntered;
    auto callbackEnteredFuture = callbackEntered.get_future();
    std::promise<void> waiterFinished;
    auto waiterFinishedFuture = waiterFinished.get_future();
    std::promise<bool> exercisedThrow;
    auto exercisedThrowFuture = exercisedThrow.get_future();

    RVX::ShaderCompileService::Config config;
    config.maxConcurrentCompiles = 1;
    RVX::ShaderCompileResult compiled;
    compiled.success = true;
    compiled.bytecode = {5, 8};
    RVX::ShaderCompileService service(std::make_unique<StaticResultCompiler>(compiled), config);

    RVX::ShaderCompileOptions options;
    const auto first = service.CompileAsync(options, [&](const RVX::ShaderCompileResult&)
    {
        callbackEntered.set_value();
        // Only throw after verifying the callback allows concurrent Wait.
        // This also lets the original implementation finish without terminate.
        const bool reentered = waiterFinishedFuture.wait_for(2s) == std::future_status::ready;
        exercisedThrow.set_value(reentered);
        if (reentered)
        {
            throw std::runtime_error("intentional shader callback failure");
        }
    });

    ASSERT_EQ(callbackEnteredFuture.wait_for(5s), std::future_status::ready);
    const auto firstResult = service.Wait(first);
    waiterFinished.set_value();
    EXPECT_TRUE(firstResult.success);
    EXPECT_EQ(firstResult.bytecode, compiled.bytecode);
    ASSERT_EQ(exercisedThrowFuture.wait_for(5s), std::future_status::ready);
    EXPECT_TRUE(exercisedThrowFuture.get());

    const auto second = service.CompileAsync(options);
    const auto secondResult = service.Wait(second);
    EXPECT_TRUE(secondResult.success);
    EXPECT_EQ(secondResult.bytecode, compiled.bytecode);
    const auto stats = service.GetStatistics();
    EXPECT_EQ(stats.totalCompiles, 2u);
    EXPECT_EQ(stats.successCount, 2u);
    EXPECT_EQ(stats.failureCount, 0u);
}

TEST_F(ShaderCompilerValidationFixture, RepairShaderCancellationReleasesCallbackOwnersWithoutLocks)
{
    using namespace std::chrono_literals;
    for (const bool cancelAll : {false, true})
    {
        SCOPED_TRACE(cancelAll);
        auto entered = std::make_shared<std::promise<void>>();
        auto enteredFuture = entered->get_future();
        std::promise<void> releaseCompile;
        std::promise<void> ownerReleased;
        auto ownerReleasedFuture = ownerReleased.get_future();
        std::promise<void> queueQueried;
        auto queueQueriedFuture = queueQueried.get_future();
        std::promise<bool> releasedWithoutLock;
        auto releasedWithoutLockFuture = releasedWithoutLock.get_future();

        RVX::ShaderCompileService::Config config;
        config.maxConcurrentCompiles = 1;
        RVX::ShaderCompileService service(
            std::make_unique<BlockingEchoCompiler>(
                entered, releaseCompile.get_future().share(), std::make_shared<std::mutex>(),
                std::make_shared<std::vector<std::string>>()),
            config);

        RVX::ShaderCompileOptions options;
        options.sourceCode = "hold the only worker";
        const auto active = service.CompileAsync(options);
        if (enteredFuture.wait_for(5s) != std::future_status::ready)
        {
            releaseCompile.set_value();
            FAIL() << "Compile never started";
        }

        auto owner = std::shared_ptr<int>(new int{}, [&](int* value)
        {
            delete value;
            ownerReleased.set_value();
            // Detect reentrant lock contention without wedging the test.
            releasedWithoutLock.set_value(queueQueriedFuture.wait_for(2s) == std::future_status::ready);
        });
        const auto pending = service.CompileAsync(options, [owner](const RVX::ShaderCompileResult&) { (void)owner; });
        owner.reset();

        auto observer = std::async(std::launch::async, [&]
        {
            const bool ranDeleter = ownerReleasedFuture.wait_for(4s) == std::future_status::ready;
            if (ranDeleter)
            {
                EXPECT_EQ(service.GetPendingCount(), 0u);
                EXPECT_EQ(service.GetStatus(pending), RVX::CompileStatus::Cancelled);
            }
            queueQueried.set_value();
            return ranDeleter;
        });

        if (cancelAll)
        {
            service.CancelAll();
        }
        else
        {
            EXPECT_TRUE(service.Cancel(pending));
        }
        releaseCompile.set_value();
        EXPECT_TRUE(service.Wait(active).success);
        EXPECT_TRUE(observer.get());
        ASSERT_EQ(releasedWithoutLockFuture.wait_for(100ms), std::future_status::ready);
        EXPECT_TRUE(releasedWithoutLockFuture.get());
    }
}

TEST_F(ShaderCompilerValidationFixture, ShaderSourceInfoDetectsIncludeMutation)
{
    TempDirectory temp("rvx_shader_source_info");
    fs::path mainPath = temp.Path() / "Main.hlsl";
    fs::path includePath = temp.Path() / "Common.hlsli";

    WriteTextFile(mainPath, "float4 main() : SV_Target { return 1; }\n");
    WriteTextFile(includePath, "static const float RVX_VALUE = 1.0;\n");

    RVX::ShaderSourceInfo info;
    info.mainFile = mainPath.string();
    info.fileHashes[info.mainFile] = RVX::ShaderSourceInfo::ComputeFileHash(mainPath);
    info.AddInclude(includePath.string(), RVX::ShaderSourceInfo::ComputeFileHash(includePath));
    info.combinedHash = info.ComputeCombinedHash();

    EXPECT_FALSE(info.HasChanged());

    WriteTextFile(includePath, "static const float RVX_VALUE = 2.0;\n");
    EXPECT_TRUE(info.HasChanged());
}

TEST_F(ShaderCompilerValidationFixture, ShaderCacheHeaderRejectsLegacyVersions)
{
    RVX::ShaderCacheHeader header;
    EXPECT_TRUE(header.IsValid());

    header.version = 1;
    EXPECT_FALSE(header.IsValid());
}

TEST_F(ShaderCompilerValidationFixture, MemoryShaderCacheInvalidatesOnIncludeMutation)
{
    TempDirectory temp("rvx_shader_cache_memory");
    fs::path mainPath = temp.Path() / "Main.hlsl";
    fs::path includePath = temp.Path() / "Common.hlsli";

    WriteTextFile(mainPath, "float4 main() : SV_Target { return RVX_VALUE; }\n");
    WriteTextFile(includePath, "static const float4 RVX_VALUE = 1.0;\n");

    RVX::ShaderCacheManager::Config config;
    config.cacheDirectory = temp.Path() / "Cache";
    config.enableMemoryCache = true;
    config.enableDiskCache = false;
    config.validateOnLoad = true;
    RVX::ShaderCacheManager cache(config);

    RVX::ShaderCacheEntry entry;
    entry.bytecode = {1, 2, 3, 4};
    entry.sourceInfo.mainFile = mainPath.string();
    entry.sourceInfo.fileHashes[entry.sourceInfo.mainFile] = RVX::ShaderSourceInfo::ComputeFileHash(mainPath);
    entry.sourceInfo.AddInclude(includePath.string(), RVX::ShaderSourceInfo::ComputeFileHash(includePath));
    entry.sourceInfo.combinedHash = entry.sourceInfo.ComputeCombinedHash();

    constexpr RVX::uint64 key = 0x1234;
    cache.Save(key, entry);

    ASSERT_TRUE(cache.Load(key).has_value());

    WriteTextFile(includePath, "static const float4 RVX_VALUE = 2.0;\n");
    EXPECT_FALSE(cache.Load(key).has_value());
}

TEST_F(
    ShaderCompilerValidationFixture,
    DiskShaderCacheRoundTripsCompleteInterfaceReflection)
{
    TempDirectory temp("rvx_shader_cache_reflection");

    RVX::ShaderCacheManager::Config config;
    config.cacheDirectory = temp.Path() / "Cache";
    config.enableMemoryCache = true;
    config.enableDiskCache = true;
    config.validateOnLoad = false;
    RVX::ShaderCacheManager cache(config);

    RVX::ShaderCacheEntry entry;
    entry.bytecode = {1, 2, 3, 4};
    entry.backend = RVX::RHIBackendType::Vulkan;
    entry.stage = RVX::RHIShaderStage::Vertex;
    entry.reflection.valid = true;
    entry.reflection.resources.push_back(
        {"ObjectData", 2, 3, RVX::RHIBindingType::StorageBuffer, 4});
    entry.reflection.pushConstants.push_back({16, 32});
    entry.reflection.inputs.push_back(
        {"TEXCOORD", 1, 5, RVX::RHIFormat::RG32_FLOAT, false});
    entry.reflection.outputs.push_back(
        {"SV_POSITION",
         0,
         RVX::RVX_INVALID_INDEX,
         RVX::RHIFormat::RGBA32_FLOAT,
         true});

    constexpr RVX::uint64 key = 0xA11CE;
    cache.Save(key, entry);
    cache.ClearMemoryCache();

    const std::optional<RVX::ShaderCacheEntry> loaded =
        cache.Load(key);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_TRUE(loaded->reflection.valid);
    ASSERT_EQ(loaded->reflection.resources.size(), 1u);
    EXPECT_EQ(loaded->reflection.resources[0].set, 2u);
    EXPECT_EQ(loaded->reflection.resources[0].binding, 3u);
    EXPECT_EQ(loaded->reflection.resources[0].count, 4u);
    ASSERT_EQ(loaded->reflection.pushConstants.size(), 1u);
    EXPECT_EQ(loaded->reflection.pushConstants[0].offset, 16u);
    EXPECT_EQ(loaded->reflection.pushConstants[0].size, 32u);
    ASSERT_EQ(loaded->reflection.inputs.size(), 1u);
    EXPECT_EQ(loaded->reflection.inputs[0].semantic, "TEXCOORD");
    EXPECT_EQ(loaded->reflection.inputs[0].semanticIndex, 1u);
    EXPECT_EQ(loaded->reflection.inputs[0].location, 5u);
    EXPECT_EQ(
        loaded->reflection.inputs[0].format,
        RVX::RHIFormat::RG32_FLOAT);
    EXPECT_FALSE(loaded->reflection.inputs[0].systemValue);
    ASSERT_EQ(loaded->reflection.outputs.size(), 1u);
    EXPECT_TRUE(loaded->reflection.outputs[0].systemValue);
    EXPECT_EQ(
        loaded->reflection.outputs[0].location,
        RVX::RVX_INVALID_INDEX);
}

#if RVX_ENABLE_DX12
TEST_F(ShaderCompilerValidationFixture, DX12CompileProducesReflectionAndSourceInfo)
{
    TempDirectory temp("rvx_shader_compile_dx12");
    fs::path shaderPath = temp.Path() / "Main.hlsl";
    fs::path includePath = temp.Path() / "Common.hlsli";
    std::string source = TestVertexShaderSource();

    WriteTextFile(includePath, "static const float3 RVX_TEST_OFFSET = float3(0.0, 0.0, 0.0);\n");
    WriteTextFile(shaderPath, source);

    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);

    std::string shaderPathString = shaderPath.string();
    RVX::ShaderCompileOptions options;
    options.stage = RVX::RHIShaderStage::Vertex;
    options.entryPoint = "main";
    options.sourceCode = source.c_str();
    options.sourcePath = shaderPathString.c_str();
    options.targetBackend = RVX::RHIBackendType::DX12;
    options.enableOptimization = false;

    const RVX::ShaderCompileSupport support = compiler->QuerySupport(options);
    ASSERT_TRUE(support.IsSupported()) << support.reason;

    RVX::ShaderCompileResult result = compiler->Compile(options);
    ASSERT_TRUE(result.success) << result.errorMessage;
    EXPECT_FALSE(result.bytecode.empty());
    EXPECT_FALSE(result.sourceInfo.IsEmpty());
    EXPECT_FALSE(result.sourceInfo.includeFiles.empty());
    EXPECT_NE(result.sourceInfo.combinedHash, 0u);

    bool sawInclude = false;
    for (const auto& include : result.sourceInfo.includeFiles)
    {
        sawInclude = sawInclude || fs::path(include).filename() == includePath.filename();
    }
    EXPECT_TRUE(sawInclude);

    auto cameraIt = std::find_if(
        result.reflection.resources.begin(),
        result.reflection.resources.end(),
        [](const RVX::ShaderReflection::ResourceBinding& binding)
        {
            return binding.name == "Camera";
        });
    ASSERT_NE(cameraIt, result.reflection.resources.end());
    EXPECT_EQ(cameraIt->set, 0u);
    EXPECT_EQ(cameraIt->binding, 0u);
    EXPECT_EQ(cameraIt->type, RVX::RHIBindingType::UniformBuffer);

    ASSERT_TRUE(result.reflection.valid);
    auto texCoordIt = std::find_if(
        result.reflection.inputs.begin(),
        result.reflection.inputs.end(),
        [](const RVX::ShaderReflection::InputAttribute& input)
        {
            return input.semantic == "TEXCOORD" &&
                   input.semanticIndex == 1;
        });
    ASSERT_NE(texCoordIt, result.reflection.inputs.end());
    EXPECT_EQ(texCoordIt->format, RVX::RHIFormat::RG32_FLOAT);
    EXPECT_FALSE(texCoordIt->systemValue);

    auto blendIndicesIt = std::find_if(
        result.reflection.inputs.begin(),
        result.reflection.inputs.end(),
        [](const RVX::ShaderReflection::InputAttribute& input)
        {
            return input.semantic == "BLENDINDICES" &&
                   input.semanticIndex == 0;
        });
    ASSERT_NE(blendIndicesIt, result.reflection.inputs.end());
    EXPECT_EQ(
        blendIndicesIt->format,
        RVX::RHIFormat::RGBA32_UINT);

    auto positionOutputIt = std::find_if(
        result.reflection.outputs.begin(),
        result.reflection.outputs.end(),
        [](const RVX::ShaderReflection::InputAttribute& output)
        {
            return output.semantic == "SV_POSITION";
        });
    ASSERT_NE(positionOutputIt, result.reflection.outputs.end());
    EXPECT_TRUE(positionOutputIt->systemValue);

    const RVX::RHIShaderInterface shaderInterface =
        RVX::BuildRHIShaderInterface(
            RVX::RHIShaderStage::Vertex,
            result.reflection);
    EXPECT_TRUE(shaderInterface.available);
    EXPECT_NE(shaderInterface.hash, 0u);
    EXPECT_EQ(
        shaderInterface.inputs.size(),
        result.reflection.inputs.size());
    EXPECT_EQ(
        shaderInterface.outputs.size(),
        result.reflection.outputs.size());

    RVX::AutoPipelineLayout layout = RVX::BuildAutoPipelineLayout({{result.reflection, RVX::RHIShaderStage::Vertex}});
    ASSERT_FALSE(layout.setLayouts.empty());
    ASSERT_FALSE(layout.setLayouts[0].entries.empty());
    EXPECT_EQ(layout.setLayouts[0].entries[0].type, RVX::RHIBindingType::UniformBuffer);
}
#endif

#if RVX_ENABLE_VULKAN
TEST_F(
    ShaderCompilerValidationFixture,
    VulkanCompilePreservesPortableInterfaceSemantics)
{
    TempDirectory temp("rvx_shader_compile_vulkan");
    const fs::path shaderPath = temp.Path() / "Main.hlsl";
    const fs::path includePath = temp.Path() / "Common.hlsli";
    const std::string source = TestVertexShaderSource();

    WriteTextFile(
        includePath,
        "static const float3 RVX_TEST_OFFSET = "
        "float3(0.0, 0.0, 0.0);\n");
    WriteTextFile(shaderPath, source);

    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);

    const std::string shaderPathString = shaderPath.string();
    RVX::ShaderCompileOptions options;
    options.stage = RVX::RHIShaderStage::Vertex;
    options.entryPoint = "main";
    options.sourceCode = source.c_str();
    options.sourcePath = shaderPathString.c_str();
    options.targetBackend = RVX::RHIBackendType::Vulkan;
    options.enableOptimization = false;

    const RVX::ShaderCompileSupport support =
        compiler->QuerySupport(options);
    ASSERT_TRUE(support.IsSupported()) << support.reason;

    const RVX::ShaderCompileResult result =
        compiler->Compile(options);
    ASSERT_TRUE(result.success) << result.errorMessage;
    ASSERT_TRUE(result.reflection.valid);

    auto findInput =
        [&result](const char* semantic, RVX::uint32 semanticIndex)
    {
        return std::find_if(
            result.reflection.inputs.begin(),
            result.reflection.inputs.end(),
            [semantic, semanticIndex](
                const RVX::ShaderReflection::InputAttribute& input)
            {
                return input.semantic == semantic &&
                       input.semanticIndex == semanticIndex;
            });
    };

    const auto positionIt = findInput("POSITION", 0);
    ASSERT_NE(positionIt, result.reflection.inputs.end());
    EXPECT_EQ(positionIt->location, 0u);
    EXPECT_EQ(positionIt->format, RVX::RHIFormat::RGB32_FLOAT);

    const auto texCoordIt = findInput("TEXCOORD", 1);
    ASSERT_NE(texCoordIt, result.reflection.inputs.end());
    EXPECT_EQ(texCoordIt->format, RVX::RHIFormat::RG32_FLOAT);

    const auto blendIndicesIt = findInput("BLENDINDICES", 0);
    ASSERT_NE(blendIndicesIt, result.reflection.inputs.end());
    EXPECT_EQ(
        blendIndicesIt->format,
        RVX::RHIFormat::RGBA32_UINT);

    const auto texCoordOutputIt = std::find_if(
        result.reflection.outputs.begin(),
        result.reflection.outputs.end(),
        [](const RVX::ShaderReflection::InputAttribute& output)
        {
            return output.semantic == "TEXCOORD" &&
                   output.semanticIndex == 1;
        });
    ASSERT_NE(texCoordOutputIt, result.reflection.outputs.end());
    EXPECT_EQ(texCoordOutputIt->format, RVX::RHIFormat::RG32_FLOAT);

    const RVX::RHIShaderInterface shaderInterface =
        RVX::BuildRHIShaderInterface(
            RVX::RHIShaderStage::Vertex,
            result.reflection);
    EXPECT_TRUE(shaderInterface.available);
    EXPECT_NE(shaderInterface.hash, 0u);
}

TEST_F(
    ShaderCompilerValidationFixture,
    VulkanCompileUsesPortableExtensionsAndDistinguishesStructuredBuffers)
{
    const std::string source = R"(
StructuredBuffer<uint> gReadOnly : register(t0, space0);
RWStructuredBuffer<uint> gReadWrite : register(u0, space1);

[numthreads(1, 1, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    gReadWrite[dispatchThreadId.x] = gReadOnly[dispatchThreadId.x];
}
)";

    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);

    RVX::ShaderCompileOptions options;
    options.stage = RVX::RHIShaderStage::Compute;
    options.entryPoint = "main";
    options.sourceCode = source.c_str();
    options.targetBackend = RVX::RHIBackendType::Vulkan;
    options.enableOptimization = false;

    const RVX::ShaderCompileSupport support =
        compiler->QuerySupport(options);
    ASSERT_TRUE(support.IsSupported()) << support.reason;

    const RVX::ShaderCompileResult result = compiler->Compile(options);
    ASSERT_TRUE(result.success) << result.errorMessage;
    ASSERT_TRUE(result.reflection.valid);

    const std::string spirvText(
        reinterpret_cast<const char*>(result.bytecode.data()),
        result.bytecode.size());
    EXPECT_EQ(
        spirvText.find("SPV_GOOGLE_hlsl_functionality1"),
        std::string::npos);
    EXPECT_EQ(
        spirvText.find("SPV_GOOGLE_user_type"),
        std::string::npos);

    const auto findResource =
        [&result](const char* name)
        {
            return std::find_if(
                result.reflection.resources.begin(),
                result.reflection.resources.end(),
                [name](const RVX::ShaderReflection::ResourceBinding& resource)
                {
                    return resource.name == name;
                });
        };

    const auto readOnlyIt = findResource("gReadOnly");
    ASSERT_NE(readOnlyIt, result.reflection.resources.end());
    EXPECT_EQ(
        readOnlyIt->type,
        RVX::RHIBindingType::ShaderResourceBuffer);

    const auto readWriteIt = findResource("gReadWrite");
    ASSERT_NE(readWriteIt, result.reflection.resources.end());
    EXPECT_EQ(
        readWriteIt->type,
        RVX::RHIBindingType::StorageBuffer);
}

TEST_F(
    ShaderCompilerValidationFixture,
    VulkanRayTracingLibrariesAllowDescriptorIndexingWithoutRayQuery)
{
    constexpr RVX::uint32 SPIRV_CAPABILITY_RAY_TRACING_KHR = 4479u;
    constexpr RVX::uint32 SPIRV_CAPABILITY_RAY_QUERY_KHR = 4472u;
    constexpr RVX::uint32 SPIRV_CAPABILITY_SHADER_NON_UNIFORM_EXT = 5301u;

    const std::string rayTracingSource = R"(
RaytracingAccelerationStructure Scene : register(t0, space0);
Texture2D<float4> MaterialTextures[] : register(t1, space0);
RWTexture2D<float4> Output : register(u0, space0);

struct RayPayload
{
    float3 radiance;
};

[shader("raygeneration")]
void RayGen()
{
    const uint materialTextureIndex =
        NonUniformResourceIndex(DispatchRaysIndex().x & 1u);
    RayDesc ray;
    ray.Origin = float3(0.0f, 0.0f, 0.0f);
    ray.Direction = float3(0.0f, 0.0f, 1.0f);
    ray.TMin = 0.001f;
    ray.TMax = 1000.0f;

    RayPayload payload = (RayPayload)0;
    TraceRay(Scene, RAY_FLAG_NONE, 0xff, 0, 0, 0, ray, payload);
    Output[DispatchRaysIndex().xy] =
        MaterialTextures[materialTextureIndex].Load(int3(0, 0, 0)) +
        float4(payload.radiance, 1.0f);
}
)";

    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);

    RVX::ShaderCompileOptions rayTracingOptions;
    rayTracingOptions.stage = RVX::RHIShaderStage::RayGeneration;
    rayTracingOptions.entryPoint = "RayGen";
    rayTracingOptions.sourceCode = rayTracingSource.c_str();
    rayTracingOptions.sourcePath = "VulkanRayTracingDescriptorIndexing.hlsl";
    rayTracingOptions.targetProfile = "lib_6_3";
    rayTracingOptions.targetBackend = RVX::RHIBackendType::Vulkan;
    rayTracingOptions.enableOptimization = false;

    const RVX::ShaderCompileSupport rayTracingSupport =
        compiler->QuerySupport(rayTracingOptions);
    ASSERT_TRUE(rayTracingSupport.IsSupported()) << rayTracingSupport.reason;

    const RVX::ShaderCompileResult rayTracingResult =
        compiler->Compile(rayTracingOptions);
    ASSERT_TRUE(rayTracingResult.success) << rayTracingResult.errorMessage;
    ASSERT_TRUE(HasSPIRVHeader(rayTracingResult.bytecode));
    EXPECT_TRUE(HasSPIRVExtension(
        rayTracingResult.bytecode,
        "SPV_KHR_ray_tracing"));
    EXPECT_TRUE(HasSPIRVExtension(
        rayTracingResult.bytecode,
        "SPV_EXT_descriptor_indexing"));
    EXPECT_FALSE(HasSPIRVExtension(
        rayTracingResult.bytecode,
        "SPV_KHR_ray_query"));
    EXPECT_TRUE(HasSPIRVCapability(
        rayTracingResult.bytecode,
        SPIRV_CAPABILITY_RAY_TRACING_KHR));
    EXPECT_TRUE(HasSPIRVCapability(
        rayTracingResult.bytecode,
        SPIRV_CAPABILITY_SHADER_NON_UNIFORM_EXT));
    EXPECT_FALSE(HasSPIRVCapability(
        rayTracingResult.bytecode,
        SPIRV_CAPABILITY_RAY_QUERY_KHR));

    const std::string rasterSource = R"(
[numthreads(1, 1, 1)]
void main()
{
}
)";
    RVX::ShaderCompileOptions rasterOptions;
    rasterOptions.stage = RVX::RHIShaderStage::Compute;
    rasterOptions.entryPoint = "main";
    rasterOptions.sourceCode = rasterSource.c_str();
    rasterOptions.sourcePath = "VulkanRasterBaseline.hlsl";
    rasterOptions.targetBackend = RVX::RHIBackendType::Vulkan;
    rasterOptions.enableOptimization = false;

    const RVX::ShaderCompileResult rasterResult = compiler->Compile(rasterOptions);
    ASSERT_TRUE(rasterResult.success) << rasterResult.errorMessage;
    ASSERT_TRUE(HasSPIRVHeader(rasterResult.bytecode));
    EXPECT_FALSE(HasSPIRVExtension(
        rasterResult.bytecode,
        "SPV_KHR_ray_tracing"));
    EXPECT_FALSE(HasSPIRVExtension(
        rasterResult.bytecode,
        "SPV_EXT_descriptor_indexing"));
    EXPECT_FALSE(HasSPIRVCapability(
        rasterResult.bytecode,
        SPIRV_CAPABILITY_RAY_TRACING_KHR));
    EXPECT_FALSE(HasSPIRVCapability(
        rasterResult.bytecode,
        SPIRV_CAPABILITY_SHADER_NON_UNIFORM_EXT));
}
#endif

#if RVX_ENABLE_DX12
TEST_F(ShaderCompilerValidationFixture, DiffuseGIExportsRemainSeparateFromDefaultSurfaceABI)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);
    std::vector<RVX::RHIBackendType> backends{RVX::RHIBackendType::DX12};
#if RVX_ENABLE_VULKAN
    backends.push_back(RVX::RHIBackendType::Vulkan);
#endif
    for (auto backend : backends)
    {
        for (bool deferred : {false, true})
        {
            const fs::path path = fs::path(RVX_SOURCE_DIR) / "Source/Runtime/Render/Shaders" /
                (deferred ? "DeferredLighting.hlsl" : "DefaultLit.hlsl");
            const std::string source = ReadTextFile(path);
            const std::string pathText = path.string();
            ASSERT_FALSE(source.empty());
            for (bool enabled : {false, true})
            {
                SCOPED_TRACE(static_cast<int>(backend));
                SCOPED_TRACE(deferred);
                SCOPED_TRACE(enabled);
                RVX::ShaderCompileOptions options;
                options.targetBackend = backend;
                options.stage = deferred ? RVX::RHIShaderStage::Compute : RVX::RHIShaderStage::Pixel;
                options.entryPoint = deferred ? "CSMain" : "PSForwardSurfaceData";
                options.sourceCode = source.c_str();
                options.sourcePath = pathText.c_str();
                if (enabled)
                    options.defines.push_back({"RVX_DIFFUSE_GI_SURFACE_EXPORTS", "1"});
                const auto result = compiler->Compile(options);
                ASSERT_TRUE(result.success) << result.errorMessage;
                ASSERT_TRUE(result.reflection.valid);
                if (!deferred)
                {
                    EXPECT_EQ(result.reflection.outputs.size(), enabled ? 8u : 6u);
                }
                else
                {
                    for (const auto& name : {"BaseIndirectDiffuse", "DiffuseResponse"})
                    {
                        const auto binding =
                            std::find_if(result.reflection.resources.begin(), result.reflection.resources.end(),
                                         [name](const auto& item) { return item.name == name; });
                        EXPECT_EQ(binding != result.reflection.resources.end(), enabled);
                        if (enabled && binding != result.reflection.resources.end())
                        {
                            EXPECT_EQ(binding->type, RVX::RHIBindingType::StorageTexture);
                            EXPECT_EQ(binding->binding, std::string_view(name) == "BaseIndirectDiffuse" ? 27u : 28u);
                        }
                    }
                }
            }
        }
    }
}

TEST_F(ShaderCompilerValidationFixture, DeferredLightingCompilesExactReflectionReplacementUAVsAsDXIL)
{
    const fs::path shaderPath =
        fs::path(RVX_SOURCE_DIR) / "Source" / "Runtime" / "Render" / "Shaders" / "DeferredLighting.hlsl";
    const std::string source = ReadTextFile(shaderPath);
    ASSERT_FALSE(source.empty()) << shaderPath.string();

    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);

    const std::string shaderPathString = shaderPath.string();
    RVX::ShaderCompileOptions options;
    options.stage = RVX::RHIShaderStage::Compute;
    options.entryPoint = "CSMain";
    options.sourceCode = source.c_str();
    options.sourcePath = shaderPathString.c_str();
    options.targetBackend = RVX::RHIBackendType::DX12;
    options.enableOptimization = false;

    const RVX::ShaderCompileSupport support = compiler->QuerySupport(options);
    ASSERT_TRUE(support.IsSupported()) << support.reason;
    const RVX::ShaderCompileResult result = compiler->Compile(options);
    ASSERT_TRUE(result.success) << result.errorMessage;
    ASSERT_TRUE(result.reflection.valid);
    EXPECT_TRUE(HasDXILContainerHeader(result.bytecode));

    const auto expectUAV = [&result](const char* name, RVX::uint32 binding)
    {
        const auto resource = std::find_if(result.reflection.resources.begin(), result.reflection.resources.end(),
                                           [name](const RVX::ShaderReflection::ResourceBinding& candidate)
                                           { return candidate.name == name; });
        ASSERT_NE(result.reflection.resources.end(), resource) << name;
        EXPECT_EQ(0u, resource->set) << name;
        EXPECT_EQ(binding, resource->binding) << name;
        EXPECT_EQ(RVX::RHIBindingType::StorageTexture, resource->type) << name;
    };
    expectUAV("BaseIndirectSpecular", 24u);
    expectUAV("SpecularResponse", 25u);
    expectUAV("ReflectionGuide", 26u);
    EXPECT_TRUE(HasTrackedInclude(result, "LayeredIndirectSpecular.hlsli"));
}

TEST_F(ShaderCompilerValidationFixture, GFX06SurfaceShadersCompileAsDXIL)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);

    RVX::ShaderCompileOptions supportOptions;
    supportOptions.stage = RVX::RHIShaderStage::Pixel;
    supportOptions.entryPoint = "PSMain";
    supportOptions.sourceCode = "float4 PSMain() : SV_TARGET { return 0.0f; }";
    supportOptions.targetBackend = RVX::RHIBackendType::DX12;

    const RVX::ShaderCompileSupport support = compiler->QuerySupport(supportOptions);
    ASSERT_TRUE(support.IsSupported()) << support.reason;

    VerifyGFX06SurfaceShaderMatrix(*compiler, RVX::RHIBackendType::DX12);
}

TEST_F(ShaderCompilerValidationFixture, GFX19SSRShadersCompileAsDXILWithProbeFallbackABI)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);

    VerifyGFX19SSRShaderMatrix(*compiler, RVX::RHIBackendType::DX12);
}

TEST_F(ShaderCompilerValidationFixture, GFX22WeightedBlendedOITShadersCompileAsDXIL)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);
    VerifyGFX22WeightedBlendedOITShaderMatrix(*compiler, RVX::RHIBackendType::DX12);
}

TEST_F(ShaderCompilerValidationFixture, GFX24ProjectionShadersCompileAsDXILWithDescriptorABI)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);
    VerifyProjectionShaders(*compiler, RVX::RHIBackendType::DX12);
}

TEST_F(ShaderCompilerValidationFixture, GFX24TAAShadersCompileAsDXILWithDescriptorABI)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);
    VerifyGFX24TAAShaderMatrix(*compiler, RVX::RHIBackendType::DX12);
}

TEST_F(ShaderCompilerValidationFixture, OpaqueSceneColorPyramidShadersCompileAsDXILWithDescriptorABI)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);
    VerifyOpaqueSceneColorPyramidShaderMatrix(*compiler, RVX::RHIBackendType::DX12);
}
#endif

#if RVX_ENABLE_VULKAN
TEST_F(ShaderCompilerValidationFixture, GFX06SurfaceShadersCompileAsSPIRV)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);

    RVX::ShaderCompileOptions supportOptions;
    supportOptions.stage = RVX::RHIShaderStage::Pixel;
    supportOptions.entryPoint = "PSMain";
    supportOptions.sourceCode = "float4 PSMain() : SV_TARGET { return 0.0f; }";
    supportOptions.targetBackend = RVX::RHIBackendType::Vulkan;

    const RVX::ShaderCompileSupport support = compiler->QuerySupport(supportOptions);
    ASSERT_TRUE(support.IsSupported()) << support.reason;

    VerifyGFX06SurfaceShaderMatrix(*compiler, RVX::RHIBackendType::Vulkan);
}

TEST_F(ShaderCompilerValidationFixture, GFX19SSRShadersCompileAsSPIRVWithProbeFallbackABI)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);

    VerifyGFX19SSRShaderMatrix(*compiler, RVX::RHIBackendType::Vulkan);
}

TEST_F(ShaderCompilerValidationFixture, GFX22WeightedBlendedOITShadersCompileAsSPIRV)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);
    VerifyGFX22WeightedBlendedOITShaderMatrix(*compiler, RVX::RHIBackendType::Vulkan);
}

TEST_F(ShaderCompilerValidationFixture, GFX24ProjectionShadersCompileAsSPIRVWithDescriptorABI)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);
    VerifyProjectionShaders(*compiler, RVX::RHIBackendType::Vulkan);
}

TEST_F(ShaderCompilerValidationFixture, GFX24TAAShadersCompileAsSPIRVWithDescriptorABI)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);
    VerifyGFX24TAAShaderMatrix(*compiler, RVX::RHIBackendType::Vulkan);
}

TEST_F(ShaderCompilerValidationFixture, OpaqueSceneColorPyramidShadersCompileAsSPIRVWithDescriptorABI)
{
    auto compiler = RVX::CreateShaderCompiler();
    ASSERT_NE(compiler, nullptr);
    VerifyOpaqueSceneColorPyramidShaderMatrix(*compiler, RVX::RHIBackendType::Vulkan);
}
#endif

TEST(ShaderCompilerPolicyValidation, LogicalSampledTextureRangesRequireDenseNamedElements)
{
    using namespace RVX;
    ShaderReflection split;
    split.valid = true;
    split.resources = {
        {"Environment[0]", 0, 7, RHIBindingType::SampledTexture, 1},
        {"Environment[1]", 0, 8, RHIBindingType::SampledTexture, 1},
        {"Environment[2]", 0, 9, RHIBindingType::SampledTexture, 1},
        {"Guide", 0, 10, RHIBindingType::SampledTexture, 1},
    };
    const auto project = [](const ShaderReflection& source) {
        return BuildRHIShaderInterface(RHIShaderStage::Pixel, source);
    };
    ShaderReflection whole;
    whole.valid = true;
    whole.resources = {{"Environment", 0, 7, RHIBindingType::SampledTexture, 3}, split.resources.back()};
    EXPECT_EQ(project(split).hash, project(whole).hash);
    const auto automatic = BuildAutoPipelineLayout({{split, RHIShaderStage::Pixel}});
    ASSERT_EQ(automatic.setLayouts.size(), 1u);
    const auto& entries = automatic.setLayouts[0].entries;
    ASSERT_EQ(entries.size(), 2u);
    EXPECT_EQ(std::count_if(entries.begin(), entries.end(), [](const auto& entry)
    {
        return entry.binding == 7u && entry.count == 3u;
    }), 1);
    EXPECT_EQ(std::count_if(entries.begin(), entries.end(), [](const auto& entry)
    {
        return entry.binding == 10u && entry.count == 1u;
    }), 1);
    EXPECT_EQ(split.resources.size(), 4u);
    EXPECT_EQ(split.resources.front().name, "Environment[0]");

    // Avoid inferring an array from adjacent slots, mixed families or a
    // partial prefix of a sparse or duplicate declaration.
    for (const auto& invalid : std::array<ShaderReflection::ResourceBinding, 6>{
        {{"Environment[1]", 0, 9, RHIBindingType::SampledTexture, 1},
         {"Environment[3]", 0, 9, RHIBindingType::SampledTexture, 1},
         {"Environment[2]", 1, 9, RHIBindingType::SampledTexture, 1},
         {"Environment[2]", 0, 11, RHIBindingType::SampledTexture, 1},
         {"Environment[2]", 0, 9, RHIBindingType::ShaderResourceBuffer, 1},
         {"Environment[2]", 0, 9, RHIBindingType::SampledTexture, 2}}})
    {
        auto copy = split;
        copy.resources[2] = invalid;
        EXPECT_EQ(project(copy).bindings.size(), 4u);
    }
    auto sparse = split;
    std::swap(sparse.resources[2], sparse.resources[3]);
    EXPECT_EQ(project(sparse).bindings.size(), 4u);
    auto separate = split;
    for (auto& resource : separate.resources)
        resource.name = "Texture" + std::to_string(resource.binding);
    EXPECT_EQ(project(separate).bindings.size(), 4u);
    auto original = split;
    original.resources[0].count = 4;
    EXPECT_EQ(project(original).bindings.size(), 4u);
}

TEST(ShaderCompilerPolicyValidation, DebugInformationDoesNotChangeOptimizationMode)
{
    RVX::ShaderCompileOptions options;

    options.enableDebugInfo = false;
    options.enableOptimization = false;
    EXPECT_EQ(
        RVX::ResolveShaderOptimizationMode(options),
        RVX::ShaderOptimizationMode::Disabled);

    options.enableDebugInfo = true;
    EXPECT_EQ(
        RVX::ResolveShaderOptimizationMode(options),
        RVX::ShaderOptimizationMode::Disabled);

    options.enableDebugInfo = false;
    options.enableOptimization = true;
    EXPECT_EQ(
        RVX::ResolveShaderOptimizationMode(options),
        RVX::ShaderOptimizationMode::Level3);

    options.enableDebugInfo = true;
    EXPECT_EQ(
        RVX::ResolveShaderOptimizationMode(options),
        RVX::ShaderOptimizationMode::Level3);

    static_assert(RVX::RVX_SHADER_COMPILER_CACHE_ABI_VERSION >= 13,
                  "Shader optimization-policy changes must invalidate cached bytecode");
}
