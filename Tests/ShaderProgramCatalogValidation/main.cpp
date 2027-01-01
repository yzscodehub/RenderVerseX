#include "Common/DeterministicShaderCompiler.h"
#include "Core/Log.h"
#include "ShaderContracts/ShaderArtifact.h"
#include "Tools/ShaderProgramCatalog.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
    namespace fs = std::filesystem;

    class TemporaryDirectory
    {
    public:
        explicit TemporaryDirectory(const char* name)
        {
            const auto stamp = std::chrono::steady_clock::now()
                .time_since_epoch().count();
            m_path = fs::temp_directory_path() /
                (std::string(name) + "_" + std::to_string(stamp));
            std::error_code error;
            fs::create_directories(m_path, error);
            EXPECT_FALSE(error) << error.message();
        }

        ~TemporaryDirectory()
        {
            std::error_code error;
            fs::remove_all(m_path, error);
        }

        const fs::path& Path() const noexcept { return m_path; }

    private:
        fs::path m_path;
    };

    class ScopedLog
    {
    public:
        ScopedLog() { RVX::Log::Initialize(); }
        ~ScopedLog() { RVX::Log::Shutdown(); }
    };

    bool WriteText(const fs::path& path, std::string_view text)
    {
        std::error_code error;
        fs::create_directories(path.parent_path(), error);
        if (error)
        {
            return false;
        }
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file.write(text.data(), static_cast<std::streamsize>(text.size()));
        return file.good();
    }

    std::string ReadText(const fs::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(file),
                std::istreambuf_iterator<char>()};
    }

    bool ContainsIdentifierCall(
        std::string_view source, std::string_view identifier)
    {
        size_t offset = 0;
        while ((offset = source.find(identifier, offset)) !=
               std::string_view::npos)
        {
            const bool leftBoundary = offset == 0 ||
                (!std::isalnum(static_cast<unsigned char>(source[offset - 1])) &&
                 source[offset - 1] != '_');
            size_t next = offset + identifier.size();
            while (next < source.size() &&
                   std::isspace(static_cast<unsigned char>(source[next])))
            {
                ++next;
            }
            if (leftBoundary && next < source.size() && source[next] == '(')
            {
                return true;
            }
            offset += identifier.size();
        }
        return false;
    }

    // These catalog assets are small, explicit shader variants. Check the
    // selecting define and actual implementation, not arbitrary transitive
    // includes. In particular the legacy GI #else has identically named hits.
    std::vector<std::string> ShaderLines(std::string_view source)
    {
        std::istringstream input{std::string(source)};
        std::vector<std::string> lines;
        bool blockComment = false;
        for (std::string line; std::getline(input, line); )
        {
            for (size_t i = 0; i < line.size(); )
            {
                if (blockComment)
                {
                    const auto end = line.find("*/", i);
                    if (end == std::string::npos)
                    {
                        line.resize(i);
                        break;
                    }
                    line.replace(i, end + 2 - i, " ");
                    blockComment = false;
                }
                else if (line.compare(i, 2, "//") == 0)
                {
                    line.resize(i);
                    break;
                }
                else if (line.compare(i, 2, "/*") == 0)
                    blockComment = true;
                else
                    ++i;
            }
            const auto start = line.find_first_not_of(" \t\r");
            if (start != std::string::npos)
                lines.emplace_back(line.substr(start, line.find_last_not_of(" \t\r") - start + 1));
        }
        if (blockComment) return {};
        return lines;
    }

    bool ContainsProgramEntry(const fs::path& path, std::string_view source,
                              std::string_view entry)
    {
        const auto asset = path.filename();
        if (asset == "DefaultLitTransport.hlsl")
        {
            const auto lines = ShaderLines(source);
            return lines.size() == 5 && lines[0] == "#if defined(RVX_GPU_SCENE_RASTER)" &&
                   lines[1].starts_with("#error ") && lines[2] == "#endif" &&
                   lines[3] == "#define RVX_MATERIAL_TRANSPORT_V3 1" &&
                   lines[4] == "#include \"DefaultLit.hlsl\"" &&
                   ContainsIdentifierCall(ReadText(path.parent_path() / "DefaultLit.hlsl"), entry);
        }
        if (asset == "SceneGIAdaptivePlan8.hlsl")
        {
            const auto lines = ShaderLines(source);
            return lines.size() == 2 && lines[0] == "#define RVX_SCENE_GI_ADAPTIVE 1" &&
                   lines[1] == "#include \"SceneGIProbePlan8.hlsl\"" && entry == "CSMain" &&
                   ContainsIdentifierCall(ReadText(path.parent_path() / "SceneGIProbePlan8.hlsl"), entry);
        }
        const bool screen = asset == "ScreenDiffuseGI.hlsl";
        const bool gather = asset == "GatherDiffuseGI.hlsl";
        const bool surface = asset == "SurfaceDiffuseGI.hlsl";
        const bool radiance = asset == "RadianceDiffuseGI.hlsl";
        const bool adaptive = asset == "AdaptiveDiffuseGI.hlsl";
        const bool extendedGather = surface || radiance || adaptive;
        if (!screen && !gather && !extendedGather && asset != "SceneDiffuseGI.hlsl")
            return ContainsIdentifierCall(source, entry);

        const auto lines = ShaderLines(source);
        const size_t first = extendedGather ? 2 : (screen || gather ? 1 : 0);
        const bool bands = asset == "SceneDiffuseGI.hlsl";
        const size_t includeLine = first + (bands ? 4 : 1);
        if (lines.size() != includeLine + 1 ||
            (bands && (lines[1] != "#if defined(__spirv__)" ||
                       lines[2] != "#define RVX_SCENE_GI_BANDS 1" ||
                       lines[3] != "#endif")) ||
            (screen && lines[0] != "#define RVX_SCENE_GI_SCREEN 1") ||
            (surface && lines[0] != "#define RVX_SCENE_GI_SURFACE_CACHE 1") ||
            (radiance && lines[0] != "#define RVX_SCENE_GI_RADIANCE_CACHE 1") ||
            (adaptive && lines[0] != "#define RVX_SCENE_GI_ADAPTIVE 1") ||
            ((gather || extendedGather) && lines[first - 1] != "#define RVX_SCENE_GI_GATHER 1") ||
            lines[first] != "#define RVX_SCENE_GI 1" ||
            lines[includeLine] != "#include \"RayTracedDiffuseGI.hlsl\"")
            return false;
        const auto shared = ReadText(path.parent_path() / "RayTracedDiffuseGI.hlsl");
        if (entry == "DiffuseGIRayGen")
            return ContainsIdentifierCall(shared, entry);

        bool sceneBranch = false;
        for (const auto& line : ShaderLines(shared))
        {
            if (line == "#if RVX_SCENE_GI")
                sceneBranch = true;
            else if (sceneBranch && line == "#include \"SceneGIHits.hlsli\"")
                return ContainsIdentifierCall(ReadText(path.parent_path() / "SceneGIHits.hlsli"), entry);
            else if (!line.starts_with("#include "))
                sceneBranch = false;
        }
        return false;
    }

    fs::path RepositoryCatalogPath()
    {
        return fs::path(RVX_SOURCE_DIR) /
            "Source/Runtime/Render/Shaders/Programs.rvxshadercatalog.json";
    }

    fs::path RepositoryShaderRoot()
    {
        return fs::path(RVX_SOURCE_DIR) / "Source/Runtime/Render/Shaders";
    }
} // namespace

TEST(ShaderProgramCatalogValidation, SceneHitCannotBeSatisfiedByLegacyEntryOrDisabledWrapper)
{
    TemporaryDirectory staging("rvx_catalog_variants");
    const auto folder = staging.Path();
    const auto path = folder / "SceneDiffuseGI.hlsl";
    const auto shared = folder / "RayTracedDiffuseGI.hlsl";
    constexpr auto wrapper = "#define RVX_SCENE_GI 1\n#if defined(__spirv__)\n"
                             "#define RVX_SCENE_GI_BANDS 1\n#endif\n"
                             "#include \"RayTracedDiffuseGI.hlsl\"\n";
    constexpr auto entry = "DiffuseGIAnyHit";
    ASSERT_TRUE(WriteText(shared, "#if RVX_SCENE_GI\n#include \"SceneGIHits.hlsli\"\n"
                                  "#else\nvoid DiffuseGIAnyHit() {}\n#endif\n"));
    EXPECT_FALSE(ContainsProgramEntry(path, wrapper, entry));
    ASSERT_TRUE(WriteText(folder / "SceneGIHits.hlsli", "void DiffuseGIAnyHit() {}\n"));
    EXPECT_TRUE(ContainsProgramEntry(path, wrapper, entry));
    EXPECT_FALSE(ContainsProgramEntry(path, wrapper, "DiffuseGIClosestHit"));
    EXPECT_FALSE(ContainsProgramEntry(path, std::string("#if 0\n") + wrapper + "#endif\n", entry));
    ASSERT_TRUE(WriteText(shared, "#if RVX_SCENE_GI\n#else\n#include \"SceneGIHits.hlsli\"\n#endif\n"));
    EXPECT_FALSE(ContainsProgramEntry(path, wrapper, entry));
}

TEST(ShaderProgramCatalogValidation, SceneDiffuseGIRequiresExactlyOneVulkanOnlyBandSelector)
{
    TemporaryDirectory staging("rvx_catalog_vulkan_bands");
    const auto folder = staging.Path();
    const auto path = folder / "SceneDiffuseGI.hlsl";
    const std::string scene = "#define RVX_SCENE_GI 1\n";
    const std::string spirv = "#if defined(__spirv__)\n";
    const std::string enable = "#define RVX_SCENE_GI_BANDS 1\n";
    const std::string tail = "#endif\n#include \"RayTracedDiffuseGI.hlsl\"\n";
    ASSERT_TRUE(WriteText(folder / "RayTracedDiffuseGI.hlsl", "void DiffuseGIRayGen() {}\n"));
    const auto wrapper = scene + spirv + enable + tail;
    EXPECT_TRUE(ContainsProgramEntry(path, wrapper, "DiffuseGIRayGen"));
    EXPECT_FALSE(ContainsProgramEntry(path, wrapper, "DiffuseGIAnyHit"));
    for (const auto& invalid : {
             scene + "#include \"RayTracedDiffuseGI.hlsl\"\n",
             scene + enable + "#include \"RayTracedDiffuseGI.hlsl\"\n",
             scene + "#if !defined(__spirv__)\n" + enable + tail,
             scene + "#if defined(__DXIL__)\n" + enable + tail,
             scene + spirv + "#define RVX_SCENE_GI_BANDS 0\n" + tail,
             scene + spirv + enable + enable + tail,
             scene + spirv + enable + "#else\n" + enable + tail,
             scene + spirv + enable + "#include \"RayTracedDiffuseGI.hlsl\"\n",
             scene + spirv + enable + "#endif\n#include \"SceneGIHits.hlsli\"\n"})
        EXPECT_FALSE(ContainsProgramEntry(path, invalid, "DiffuseGIRayGen")) << invalid;
    for (const auto* other : {"ScreenDiffuseGI.hlsl", "GatherDiffuseGI.hlsl", "SurfaceDiffuseGI.hlsl",
                              "RadianceDiffuseGI.hlsl", "AdaptiveDiffuseGI.hlsl"})
        EXPECT_FALSE(ContainsProgramEntry(folder / other, wrapper, "DiffuseGIRayGen"));
}

TEST(ShaderProgramCatalogValidation, ScreenDiffuseGIRequiresBothDefinesAndSceneImplementations)
{
    TemporaryDirectory staging("rvx_catalog_screen");
    const auto folder = staging.Path();
    const auto path = folder / "ScreenDiffuseGI.hlsl";
    constexpr auto screen = "#define RVX_SCENE_GI_SCREEN 1\n";
    constexpr auto scene = "#define RVX_SCENE_GI 1\n";
    constexpr auto include = "#include \"RayTracedDiffuseGI.hlsl\"\n";
    const std::string wrapper = std::string(screen) + scene + include;
    ASSERT_TRUE(WriteText(folder / "RayTracedDiffuseGI.hlsl",
        "#if RVX_SCENE_GI\n#include \"SceneGIHits.hlsli\"\n#else\nvoid DiffuseGIMiss() {}\n#endif\n"
        "void DiffuseGIRayGen() {}\n"));
    EXPECT_TRUE(ContainsProgramEntry(path, "/* test */\n" + wrapper + "// end\n", "DiffuseGIRayGen"));
    EXPECT_FALSE(ContainsProgramEntry(path, wrapper, "DiffuseGIMiss"));
    ASSERT_TRUE(WriteText(folder / "SceneGIHits.hlsli", "void DiffuseGIMiss() {}\n"));
    EXPECT_TRUE(ContainsProgramEntry(path, wrapper, "DiffuseGIMiss"));
    EXPECT_FALSE(ContainsProgramEntry(path, std::string(scene) + include, "DiffuseGIMiss"));
    EXPECT_FALSE(ContainsProgramEntry(path, std::string(screen) + include, "DiffuseGIMiss"));
    EXPECT_FALSE(ContainsProgramEntry(path, std::string(scene) + screen + include, "DiffuseGIMiss"));
    EXPECT_FALSE(ContainsProgramEntry(path, "#if 0\n" + wrapper + "#endif\n", "DiffuseGIRayGen"));
    EXPECT_FALSE(ContainsProgramEntry(folder / "SceneDiffuseGI.hlsl", wrapper, "DiffuseGIRayGen"));
}

TEST(ShaderProgramCatalogValidation, GatherDiffuseGIRequiresItsOwnSelectorAndSceneImplementations)
{
    TemporaryDirectory staging("rvx_catalog_gather");
    const auto folder = staging.Path();
    const auto path = folder / "GatherDiffuseGI.hlsl";
    const std::string gather = "#define RVX_SCENE_GI_GATHER 1\n";
    const std::string screen = "#define RVX_SCENE_GI_SCREEN 1\n";
    const std::string scene = "#define RVX_SCENE_GI 1\n";
    const std::string include = "#include \"RayTracedDiffuseGI.hlsl\"\n";
    const auto wrapper = gather + scene + include;
    ASSERT_TRUE(WriteText(folder / "RayTracedDiffuseGI.hlsl",
        "#if RVX_SCENE_GI\n#include \"SceneGIHits.hlsli\"\n#else\nvoid DiffuseGIAnyHit() {}\n#endif\n"
        "void DiffuseGIRayGen() {}\n"));
    EXPECT_TRUE(ContainsProgramEntry(path, wrapper, "DiffuseGIRayGen"));
    EXPECT_FALSE(ContainsProgramEntry(path, wrapper, "DiffuseGIAnyHit"));
    ASSERT_TRUE(WriteText(folder / "SceneGIHits.hlsli", "void DiffuseGIAnyHit() {}\n"));
    EXPECT_TRUE(ContainsProgramEntry(path, wrapper, "DiffuseGIAnyHit"));
    for (const auto& invalid : {scene + include, gather + include, scene + gather + include,
                                screen + scene + include, screen + wrapper, "#if 0\n" + wrapper + "#endif\n"})
        EXPECT_FALSE(ContainsProgramEntry(path, invalid, "DiffuseGIRayGen")) << invalid;
    EXPECT_FALSE(ContainsProgramEntry(folder / "ScreenDiffuseGI.hlsl", wrapper, "DiffuseGIRayGen"));
    EXPECT_FALSE(ContainsProgramEntry(folder / "SceneDiffuseGI.hlsl", wrapper, "DiffuseGIRayGen"));
}

TEST(ShaderProgramCatalogValidation, SurfaceDiffuseGIRequiresOrderedSelectorsAndSceneHitPrograms)
{
    TemporaryDirectory staging("rvx_catalog_surface");
    const auto folder = staging.Path();
    const auto path = folder / "SurfaceDiffuseGI.hlsl";
    const std::string surface = "#define RVX_SCENE_GI_SURFACE_CACHE 1\n";
    const std::string gather = "#define RVX_SCENE_GI_GATHER 1\n";
    const std::string scene = "#define RVX_SCENE_GI 1\n";
    const std::string include = "#include \"RayTracedDiffuseGI.hlsl\"\n";
    const auto wrapper = surface + gather + scene + include;
    ASSERT_TRUE(WriteText(folder / "RayTracedDiffuseGI.hlsl",
        "#if RVX_SCENE_GI\n#include \"SceneGIHits.hlsli\"\n#else\nvoid DiffuseGIClosestHit() {}\n#endif\n"
        "void DiffuseGIRayGen() {}\n"));
    EXPECT_TRUE(ContainsProgramEntry(path, wrapper, "DiffuseGIRayGen"));
    EXPECT_FALSE(ContainsProgramEntry(path, wrapper, "DiffuseGIClosestHit"));
    ASSERT_TRUE(WriteText(folder / "SceneGIHits.hlsli", "void DiffuseGIClosestHit() {}\n"));
    EXPECT_TRUE(ContainsProgramEntry(path, wrapper, "DiffuseGIClosestHit"));
    for (const auto& invalid : {gather + scene + include, surface + scene + include, surface + gather + include,
                                gather + surface + scene + include, surface + scene + gather + include,
                                "#define RVX_SCENE_GI_SCREEN 1\n" + wrapper, "#if 0\n" + wrapper + "#endif\n"})
        EXPECT_FALSE(ContainsProgramEntry(path, invalid, "DiffuseGIRayGen")) << invalid;
    for (const auto* other : {"SceneDiffuseGI.hlsl", "ScreenDiffuseGI.hlsl", "GatherDiffuseGI.hlsl"})
        EXPECT_FALSE(ContainsProgramEntry(folder / other, wrapper, "DiffuseGIRayGen"));
}

TEST(ShaderProgramCatalogValidation, RadianceDiffuseGIRejectsSurfaceSelectorsAndLegacyHits)
{
    TemporaryDirectory staging("rvx_catalog_radiance");
    const auto folder = staging.Path();
    const auto path = folder / "RadianceDiffuseGI.hlsl";
    const std::string radiance = "#define RVX_SCENE_GI_RADIANCE_CACHE 1\n";
    const std::string surface = "#define RVX_SCENE_GI_SURFACE_CACHE 1\n";
    const std::string gather = "#define RVX_SCENE_GI_GATHER 1\n";
    const std::string scene = "#define RVX_SCENE_GI 1\n";
    const std::string include = "#include \"RayTracedDiffuseGI.hlsl\"\n";
    const auto wrapper = radiance + gather + scene + include;
    ASSERT_TRUE(WriteText(folder / "RayTracedDiffuseGI.hlsl",
        "#if RVX_SCENE_GI\n#include \"SceneGIHits.hlsli\"\n#else\nvoid DiffuseGIClosestHit() {}\n#endif\n"
        "void DiffuseGIRayGen() {}\n"));
    EXPECT_TRUE(ContainsProgramEntry(path, wrapper, "DiffuseGIRayGen"));
    EXPECT_FALSE(ContainsProgramEntry(path, wrapper, "DiffuseGIClosestHit"));
    ASSERT_TRUE(WriteText(folder / "SceneGIHits.hlsli", "void DiffuseGIClosestHit() {}\n"));
    EXPECT_TRUE(ContainsProgramEntry(path, wrapper, "DiffuseGIClosestHit"));
    for (const auto& invalid : {gather + scene + include, radiance + scene + include, radiance + gather + include,
                                gather + radiance + scene + include, radiance + scene + gather + include,
                                surface + gather + scene + include, surface + wrapper, "#if 0\n" + wrapper + "#endif\n"})
        EXPECT_FALSE(ContainsProgramEntry(path, invalid, "DiffuseGIRayGen")) << invalid;
    for (const auto* other : {"SceneDiffuseGI.hlsl", "ScreenDiffuseGI.hlsl",
                              "GatherDiffuseGI.hlsl", "SurfaceDiffuseGI.hlsl"})
        EXPECT_FALSE(ContainsProgramEntry(folder / other, wrapper, "DiffuseGIRayGen"));
}

TEST(ShaderProgramCatalogValidation, AdaptiveDiffuseGIRequiresItsOwnTraceAndPlanSelectors)
{
    TemporaryDirectory staging("rvx_catalog_adaptive");
    const auto folder = staging.Path();
    const auto trace = folder / "AdaptiveDiffuseGI.hlsl";
    const auto plan = folder / "SceneGIAdaptivePlan8.hlsl";
    const std::string adaptive = "#define RVX_SCENE_GI_ADAPTIVE 1\n";
    const std::string gather = "#define RVX_SCENE_GI_GATHER 1\n";
    const std::string scene = "#define RVX_SCENE_GI 1\n";
    const std::string include = "#include \"RayTracedDiffuseGI.hlsl\"\n";
    const std::string planner = "#include \"SceneGIProbePlan8.hlsl\"\n";
    const auto wrapper = adaptive + gather + scene + include;
    ASSERT_TRUE(WriteText(folder / "RayTracedDiffuseGI.hlsl",
        "#if RVX_SCENE_GI\n#include \"SceneGIHits.hlsli\"\n#else\nvoid DiffuseGIMiss() {}\n#endif\n"
        "void DiffuseGIRayGen() {}\n"));
    EXPECT_TRUE(ContainsProgramEntry(trace, wrapper, "DiffuseGIRayGen"));
    EXPECT_FALSE(ContainsProgramEntry(trace, wrapper, "DiffuseGIMiss"));
    ASSERT_TRUE(WriteText(folder / "SceneGIHits.hlsli", "void DiffuseGIMiss() {}\n"));
    EXPECT_TRUE(ContainsProgramEntry(trace, wrapper, "DiffuseGIMiss"));
    for (const auto& invalid : {gather + scene + include, adaptive + scene + include, adaptive + gather + include,
                                gather + adaptive + scene + include, adaptive + scene + gather + include,
                                "#define RVX_SCENE_GI_RADIANCE_CACHE 1\n" + gather + scene + include,
                                "#define RVX_SCENE_GI_SURFACE_CACHE 1\n" + wrapper})
        EXPECT_FALSE(ContainsProgramEntry(trace, invalid, "DiffuseGIRayGen")) << invalid;
    for (const auto* other : {"GatherDiffuseGI.hlsl", "SurfaceDiffuseGI.hlsl", "RadianceDiffuseGI.hlsl"})
        EXPECT_FALSE(ContainsProgramEntry(folder / other, wrapper, "DiffuseGIRayGen"));
    EXPECT_FALSE(ContainsProgramEntry(plan, adaptive + planner, "CSMain"));
    ASSERT_TRUE(WriteText(folder / "SceneGIProbePlan8.hlsl", "void CSMain() {}\n"));
    EXPECT_TRUE(ContainsProgramEntry(plan, adaptive + planner, "CSMain"));
    EXPECT_FALSE(ContainsProgramEntry(plan, planner, "CSMain"));
    EXPECT_FALSE(ContainsProgramEntry(plan, gather + planner, "CSMain"));
    EXPECT_FALSE(ContainsProgramEntry(plan, adaptive + "#include \"SceneGIProbeGather8.hlsl\"\n", "CSMain"));
    EXPECT_FALSE(ContainsProgramEntry(plan, adaptive + planner, "DiffuseGIRayGen"));
}

TEST(ShaderProgramCatalogValidation, SceneAndScreenProgramsHaveDistinctFourStageArtifacts)
{
    using Stage = RVX::RHIShaderStage;
    using Backend = RVX::RHIBackendType;
    std::vector<RVX::Tools::ShaderProgramCatalogEntry> entries;
    std::string error;
    ASSERT_TRUE(RVX::Tools::LoadShaderProgramCatalog(RepositoryCatalogPath(), entries, error)) << error;
    const std::map<Stage, std::string> expected{
        {Stage::RayGeneration, "DiffuseGIRayGen"}, {Stage::Miss, "DiffuseGIMiss"},
        {Stage::AnyHit, "DiffuseGIAnyHit"}, {Stage::ClosestHit, "DiffuseGIClosestHit"}};
    std::set<std::string> artifacts;
    const std::map<Stage, std::string> compute{{Stage::Compute, "CSMain"}};
    const auto check = [&](const char* asset, const std::map<Stage, std::string>& stages)
    {
        SCOPED_TRACE(asset);
        std::map<Stage, std::string> actual;
        for (const auto& entry : entries)
        {
            if (entry.logicalAssetId != asset) continue;
            ASSERT_TRUE(actual.emplace(entry.stage, entry.entryPoint).second);
            EXPECT_TRUE(entry.defines.empty());
            ASSERT_EQ(entry.backends.size(), 2u);
            for (auto backend : {Backend::DX12, Backend::Vulkan})
            {
                ASSERT_NE(std::find(entry.backends.begin(), entry.backends.end(), backend), entry.backends.end());
                RVX::ShaderProgramRequest request;
                ASSERT_TRUE(RVX::Tools::ResolveShaderProgramCatalogEntry(entry, backend, request, error)) << error;
                EXPECT_TRUE(artifacts.insert(RVX::BuildShaderArtifactRelativePath(request).generic_string()).second);
            }
        }
        EXPECT_EQ(actual, stages);
    };
    check("RayTracing/SceneDiffuseGI.hlsl", expected);
    check("RayTracing/ScreenDiffuseGI.hlsl", expected);
    check("RayTracing/GatherDiffuseGI.hlsl", expected);
    check("RayTracing/SurfaceDiffuseGI.hlsl", expected);
    check("RayTracing/RadianceDiffuseGI.hlsl", expected);
    check("RayTracing/AdaptiveDiffuseGI.hlsl", expected);
    check("RayTracing/SceneGIAdaptivePlan8.hlsl", compute);
    check("RayTracing/SceneGIProbePlan8.hlsl", compute);
    check("RayTracing/SceneGIProbeGather8.hlsl", compute);
    EXPECT_EQ(artifacts.size(), 54u);
}

TEST(ShaderProgramCatalogValidation, TransportVariantRequiresBothMaterialSelectionAndPixelEntry)
{
    TemporaryDirectory staging("rvx_catalog_transport");
    const auto path = staging.Path() / "DefaultLitTransport.hlsl";
    const auto wrapper = ReadText(RepositoryShaderRoot() / path.filename());
    ASSERT_TRUE(WriteText(staging.Path() / "DefaultLit.hlsl", "void PSMain() {}\n"));
    EXPECT_TRUE(ContainsProgramEntry(path, wrapper, "PSMain"));
    EXPECT_FALSE(ContainsProgramEntry(path, wrapper, "PSForwardSurfaceData"));
    EXPECT_FALSE(ContainsProgramEntry(path, "#include \"DefaultLit.hlsl\"\n", "PSMain"));
}

TEST(ShaderProgramCatalogValidation,
     RepositoryCatalogReferencesExistingProgramsAndUniqueArtifacts)
{
    std::vector<RVX::Tools::ShaderProgramCatalogEntry> entries;
    std::string error;
    ASSERT_TRUE(RVX::Tools::LoadShaderProgramCatalog(
        RepositoryCatalogPath(), entries, error)) << error;
    ASSERT_GE(entries.size(), 80u);

    const std::array backends = {
        RVX::RHIBackendType::DX11,
        RVX::RHIBackendType::DX12,
        RVX::RHIBackendType::Vulkan,
        RVX::RHIBackendType::Metal,
        RVX::RHIBackendType::OpenGL,
    };
    std::map<RVX::RHIBackendType, size_t> backendCounts;
    std::set<std::string> outputIdentities;
    std::map<std::string, std::string> sourceCache;
    for (const RVX::Tools::ShaderProgramCatalogEntry& entry : entries)
    {
        const fs::path sourcePath =
            RepositoryShaderRoot() / entry.logicalAssetId;
        ASSERT_TRUE(fs::is_regular_file(sourcePath)) << sourcePath;
        const std::string key = sourcePath.generic_string();
        const std::string& source = sourceCache.try_emplace(
            key, ReadText(sourcePath)).first->second;
        ASSERT_FALSE(source.empty()) << sourcePath;
        EXPECT_TRUE(ContainsProgramEntry(sourcePath, source, entry.entryPoint))
            << sourcePath << ": " << entry.entryPoint;

        for (RVX::RHIBackendType backend : backends)
        {
            if (std::find(
                    entry.backends.begin(), entry.backends.end(), backend) ==
                entry.backends.end())
            {
                continue;
            }
            RVX::ShaderProgramRequest request;
            ASSERT_TRUE(RVX::Tools::ResolveShaderProgramCatalogEntry(
                entry, backend, request, error)) << error;
            const std::string identity =
                RVX::BuildShaderArtifactRelativePath(request).generic_string();
            EXPECT_TRUE(outputIdentities.insert(identity).second) << identity;
            ++backendCounts[backend];
        }
    }
    for (RVX::RHIBackendType backend : backends)
    {
        EXPECT_GT(backendCounts[backend], 0u);
    }
}

TEST(ShaderProgramCatalogValidation,
     TAAUsesOneResolveProgramAndHasNoIndependentHistoryStore)
{
    std::vector<RVX::Tools::ShaderProgramCatalogEntry> entries;
    std::string error;
    ASSERT_TRUE(RVX::Tools::LoadShaderProgramCatalog(
        RepositoryCatalogPath(), entries, error)) << error;

    std::vector<const RVX::Tools::ShaderProgramCatalogEntry*> taaEntries;
    for (const RVX::Tools::ShaderProgramCatalogEntry& entry : entries)
    {
        if (entry.logicalAssetId == "PostProcess/TAA.hlsl")
        {
            taaEntries.push_back(&entry);
        }
    }
    ASSERT_EQ(taaEntries.size(), static_cast<size_t>(2));

    const auto findEntry = [&taaEntries](
                               RVX::RHIShaderStage stage,
                               std::string_view entryPoint)
    {
        return std::find_if(
            taaEntries.begin(), taaEntries.end(),
            [stage, entryPoint](
                const RVX::Tools::ShaderProgramCatalogEntry* entry)
            {
                return entry != nullptr && entry->stage == stage &&
                       entry->entryPoint == entryPoint;
            });
    };
    EXPECT_NE(findEntry(RVX::RHIShaderStage::Vertex, "VSMain"),
              taaEntries.end());
    EXPECT_NE(findEntry(RVX::RHIShaderStage::Pixel, "PSResolve"),
              taaEntries.end());
    EXPECT_EQ(findEntry(RVX::RHIShaderStage::Pixel, "PSStore"),
              taaEntries.end());

    const auto resolve = findEntry(
        RVX::RHIShaderStage::Pixel, "PSResolve");
    ASSERT_NE(resolve, taaEntries.end());
    const std::array expectedBackends = {
        RVX::RHIBackendType::DX11,
        RVX::RHIBackendType::DX12,
        RVX::RHIBackendType::Vulkan,
        RVX::RHIBackendType::Metal,
        RVX::RHIBackendType::OpenGL,
    };
    for (const RVX::RHIBackendType backend : expectedBackends)
    {
        EXPECT_NE(std::find((*resolve)->backends.begin(),
                            (*resolve)->backends.end(),
                            backend),
                  (*resolve)->backends.end());
    }
}

TEST(ShaderProgramCatalogValidation,
     SymbolicBackendDefinesResolveToExplicitPermutationValues)
{
    RVX::Tools::ShaderProgramCatalogEntry entry;
    entry.logicalAssetId = "PostProcess/Test.hlsl";
    entry.stage = RVX::RHIShaderStage::Pixel;
    entry.entryPoint = "PSMain";
    entry.backends = {
        RVX::RHIBackendType::DX12,
        RVX::RHIBackendType::Vulkan,
    };
    entry.defines = {{"RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y", "$backend.clipY"}};

    RVX::ShaderProgramRequest request;
    std::string error;
    ASSERT_TRUE(RVX::Tools::ResolveShaderProgramCatalogEntry(
        entry, RVX::RHIBackendType::DX12, request, error)) << error;
    ASSERT_EQ(request.defines.size(), 1u);
    EXPECT_EQ(request.defines.front().value, "0");

    ASSERT_TRUE(RVX::Tools::ResolveShaderProgramCatalogEntry(
        entry, RVX::RHIBackendType::Vulkan, request, error)) << error;
    ASSERT_EQ(request.defines.size(), 1u);
    EXPECT_EQ(request.defines.front().value, "1");

    entry.defines.front().value = "$backend.unknown";
    EXPECT_FALSE(RVX::Tools::ResolveShaderProgramCatalogEntry(
        entry, RVX::RHIBackendType::DX12, request, error));
    EXPECT_NE(error.find("unknown symbolic define"), std::string::npos);
}

TEST(ShaderProgramCatalogValidation,
     GPUCullingRuntimeProgramsAreCoveredByTheCookCatalog)
{
    std::vector<RVX::Tools::ShaderProgramCatalogEntry> entries;
    std::string error;
    ASSERT_TRUE(RVX::Tools::LoadShaderProgramCatalog(
        RepositoryCatalogPath(), entries, error)) << error;

    std::set<std::string> cookedPrograms;
    for (const RVX::Tools::ShaderProgramCatalogEntry& entry : entries)
    {
        RVX::ShaderProgramRequest request;
        if (RVX::Tools::ResolveShaderProgramCatalogEntry(
                entry, RVX::RHIBackendType::DX12, request, error))
        {
            cookedPrograms.insert(
                RVX::BuildShaderArtifactRelativePath(request).generic_string());
        }
    }

    for (const char* entryPoint : {
             "CSFrustumCull", "CSCompactDraws", "CSFinalizeDrawGroups"})
    {
        RVX::ShaderProgramRequest request;
        request.logicalAssetId = "GPUDriven/GPUCulling.hlsl";
        request.stage = RVX::RHIShaderStage::Compute;
        request.entryPoint = entryPoint;
        request.backend = RVX::RHIBackendType::DX12;
        EXPECT_TRUE(cookedPrograms.contains(
            RVX::BuildShaderArtifactRelativePath(request).generic_string()))
            << entryPoint;
    }
}

TEST(ShaderProgramCatalogValidation,
     ParticleBillboardProgramsAreCookedForEveryRasterBackend)
{
    std::vector<RVX::Tools::ShaderProgramCatalogEntry> entries;
    std::string error;
    ASSERT_TRUE(RVX::Tools::LoadShaderProgramCatalog(
        RepositoryCatalogPath(), entries, error)) << error;

    const fs::path sourcePath =
        RepositoryShaderRoot() / "Particle" / "ParticleBillboard.hlsl";
    ASSERT_TRUE(fs::is_regular_file(sourcePath)) << sourcePath;
    const std::string source = ReadText(sourcePath);
    EXPECT_NE(source.find("../Include/FullscreenTriangle.hlsli"),
              std::string::npos);
    EXPECT_NE(source.find("gAuxiliaryTexture.Load"), std::string::npos)
        << "D32 soft depth must use an exact integer texel fetch";
    EXPECT_EQ(source.find("gAuxiliaryTexture.SampleLevel"),
              std::string::npos)
        << "D32 soft depth must not linearly filter across discontinuities";

    const std::array expectedBackends = {
        RVX::RHIBackendType::DX11,
        RVX::RHIBackendType::DX12,
        RVX::RHIBackendType::Vulkan,
        RVX::RHIBackendType::Metal,
        RVX::RHIBackendType::OpenGL,
    };

    const auto findProgram = [&entries](RVX::RHIShaderStage stage,
                                        std::string_view entryPoint)
        -> const RVX::Tools::ShaderProgramCatalogEntry*
    {
        const auto it = std::find_if(
            entries.begin(), entries.end(),
            [stage, entryPoint](const RVX::Tools::ShaderProgramCatalogEntry& entry)
            {
                return entry.logicalAssetId == "Particle/ParticleBillboard.hlsl" &&
                       entry.stage == stage && entry.entryPoint == entryPoint;
            });
        return it == entries.end() ? nullptr : &*it;
    };

    for (const auto [stage, entryPoint] : {
             std::pair{RVX::RHIShaderStage::Vertex, std::string_view{"VSMain"}},
             std::pair{RVX::RHIShaderStage::Pixel, std::string_view{"PSMain"}},
             std::pair{RVX::RHIShaderStage::Pixel,
                       std::string_view{"PSWeightedBlendedOIT"}},
             std::pair{RVX::RHIShaderStage::Vertex,
                       std::string_view{"DistortionVS"}},
             std::pair{RVX::RHIShaderStage::Pixel,
                       std::string_view{"PSDistortionMain"}},
             std::pair{RVX::RHIShaderStage::Vertex,
                       std::string_view{"DistortionCompositeVS"}},
             std::pair{RVX::RHIShaderStage::Pixel,
                       std::string_view{"DistortionCompositePS"}}})
    {
        const RVX::Tools::ShaderProgramCatalogEntry* program =
            findProgram(stage, entryPoint);
        ASSERT_NE(program, nullptr) << entryPoint;
        const auto clipYDefine = std::find_if(
            program->defines.begin(), program->defines.end(),
            [](const RVX::ShaderMacro& define)
            {
                return define.name == "RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y" &&
                       define.value == "$backend.clipY";
            });
        ASSERT_NE(clipYDefine, program->defines.end())
            << entryPoint
            << " includes the shared fullscreen helper and therefore needs the backend clip-Y permutation";

        for (const RVX::RHIBackendType backend : expectedBackends)
        {
            EXPECT_NE(std::find(program->backends.begin(), program->backends.end(), backend),
                      program->backends.end())
                << entryPoint;

            RVX::ShaderProgramRequest request;
            ASSERT_TRUE(RVX::Tools::ResolveShaderProgramCatalogEntry(
                *program, backend, request, error)) << error;
            EXPECT_EQ(request.logicalAssetId, "Particle/ParticleBillboard.hlsl");
            EXPECT_EQ(request.stage, stage);
            EXPECT_EQ(request.entryPoint, entryPoint);
            EXPECT_EQ(request.backend, backend);
            const auto resolvedClipYDefine = std::find_if(
                request.defines.begin(), request.defines.end(),
                [](const RVX::ShaderMacro& define)
                {
                    return define.name == "RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y";
                });
            ASSERT_NE(resolvedClipYDefine, request.defines.end()) << entryPoint;
            EXPECT_TRUE(resolvedClipYDefine->value == "0" ||
                        resolvedClipYDefine->value == "1");
        }
    }
}

TEST(ShaderProgramCatalogValidation,
     WeightedBlendedOITProgramsAreCookedForEveryRasterBackend)
{
    std::vector<RVX::Tools::ShaderProgramCatalogEntry> entries;
    std::string error;
    ASSERT_TRUE(RVX::Tools::LoadShaderProgramCatalog(
        RepositoryCatalogPath(), entries, error)) << error;

    struct ExpectedProgram
    {
        std::string_view asset;
        RVX::RHIShaderStage stage;
        std::string_view entry;
        bool needsClipYDefine = false;
    };
    constexpr std::array expectedPrograms = {
        ExpectedProgram{"DefaultLit.hlsl", RVX::RHIShaderStage::Pixel,
                        "PSWeightedBlendedOIT", false},
        ExpectedProgram{"Particle/ParticleBillboard.hlsl",
                        RVX::RHIShaderStage::Pixel,
                        "PSWeightedBlendedOIT", true},
        ExpectedProgram{"Translucency/WeightedBlendedOITComposite.hlsl",
                        RVX::RHIShaderStage::Vertex, "VSMain", true},
        ExpectedProgram{"Translucency/WeightedBlendedOITComposite.hlsl",
                        RVX::RHIShaderStage::Pixel, "PSMain", true},
    };
    constexpr std::array expectedBackends = {
        RVX::RHIBackendType::DX11,
        RVX::RHIBackendType::DX12,
        RVX::RHIBackendType::Vulkan,
        RVX::RHIBackendType::Metal,
        RVX::RHIBackendType::OpenGL,
    };

    for (const ExpectedProgram& expected : expectedPrograms)
    {
        const auto program = std::find_if(
            entries.begin(), entries.end(),
            [&expected](const RVX::Tools::ShaderProgramCatalogEntry& entry)
            {
                return entry.logicalAssetId == expected.asset &&
                       entry.stage == expected.stage &&
                       entry.entryPoint == expected.entry;
            });
        ASSERT_NE(program, entries.end())
            << expected.asset << ":" << expected.entry;
        EXPECT_EQ(program->backends.size(), expectedBackends.size());
        for (const RVX::RHIBackendType backend : expectedBackends)
        {
            EXPECT_NE(std::find(program->backends.begin(),
                                program->backends.end(), backend),
                      program->backends.end())
                << expected.asset << ":" << expected.entry;
        }

        const auto clipYDefine = std::find_if(
            program->defines.begin(), program->defines.end(),
            [](const RVX::ShaderMacro& define)
            {
                return define.name ==
                           "RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y" &&
                       define.value == "$backend.clipY";
            });
        EXPECT_EQ(clipYDefine != program->defines.end(),
                  expected.needsClipYDefine)
            << expected.asset << ":" << expected.entry;
    }

    const fs::path shaderRoot = RepositoryShaderRoot();
    const std::string sharedSource = ReadText(
        shaderRoot / "Translucency" / "WeightedBlendedOIT.hlsli");
    const std::string defaultLitSource =
        ReadText(shaderRoot / "DefaultLit.hlsl");
    const std::string particleSource =
        ReadText(shaderRoot / "Particle" / "ParticleBillboard.hlsl");
    const std::string compositeSource = ReadText(
        shaderRoot / "Translucency" /
        "WeightedBlendedOITComposite.hlsl");
    EXPECT_NE(sharedSource.find("RVXWeightedBlendedOITWeight"),
              std::string::npos);
    EXPECT_NE(sharedSource.find("RVX_WEIGHTED_OIT_MAX_WEIGHT = 4.0f"),
              std::string::npos);
    EXPECT_NE(sharedSource.find("RVX_WEIGHTED_OIT_MAX_HDR_CHANNEL = 16.0f"),
              std::string::npos);
    EXPECT_NE(sharedSource.find("RVXCanonicalizeWeightedBlendedOITDepth"),
              std::string::npos);
    EXPECT_NE(defaultLitSource.find("!eligibleShadingModel || !eligibleBlendMode"),
              std::string::npos);
    EXPECT_NE(particleSource.find("if (input.BlendMode > 1u)"),
              std::string::npos);
    EXPECT_EQ(compositeSource.find("SourceSceneHDR"), std::string::npos);
    EXPECT_NE(compositeSource.find("OITAccumulation.Load"),
              std::string::npos);
    EXPECT_NE(compositeSource.find("OITRevealage.Load"),
              std::string::npos);
    EXPECT_NE(compositeSource.find(
                  "output.SceneHDR = float4(resolved * coverage, coverage);"),
              std::string::npos);
}

TEST(ShaderProgramCatalogValidation,
     OpaqueSceneColorPyramidProgramsAreCookedForEveryRasterBackend)
{
    std::vector<RVX::Tools::ShaderProgramCatalogEntry> entries;
    std::string error;
    ASSERT_TRUE(RVX::Tools::LoadShaderProgramCatalog(
        RepositoryCatalogPath(), entries, error)) << error;

    constexpr std::array expectedBackends = {
        RVX::RHIBackendType::DX11,
        RVX::RHIBackendType::DX12,
        RVX::RHIBackendType::Vulkan,
        RVX::RHIBackendType::Metal,
        RVX::RHIBackendType::OpenGL,
    };
    for (const auto [stage, entryPoint] : {
             std::pair{RVX::RHIShaderStage::Vertex,
                       std::string_view{"VSMain"}},
             std::pair{RVX::RHIShaderStage::Pixel,
                       std::string_view{"PSMain"}}})
    {
        const auto program = std::find_if(
            entries.begin(), entries.end(),
            [stage, entryPoint](
                const RVX::Tools::ShaderProgramCatalogEntry& entry)
            {
                return entry.logicalAssetId ==
                           "PostProcess/OpaqueSceneColorPyramid.hlsl" &&
                       entry.stage == stage && entry.entryPoint == entryPoint;
            });
        ASSERT_NE(program, entries.end()) << entryPoint;
        EXPECT_EQ(program->backends.size(), expectedBackends.size());
        for (const RVX::RHIBackendType backend : expectedBackends)
        {
            EXPECT_NE(std::find(program->backends.begin(),
                                program->backends.end(), backend),
                      program->backends.end()) << entryPoint;

            RVX::ShaderProgramRequest request;
            ASSERT_TRUE(RVX::Tools::ResolveShaderProgramCatalogEntry(
                *program, backend, request, error)) << error;
            const auto clipY = std::find_if(
                request.defines.begin(), request.defines.end(),
                [](const RVX::ShaderMacro& define)
                {
                    return define.name ==
                        "RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y";
                });
            ASSERT_NE(clipY, request.defines.end()) << entryPoint;
            EXPECT_TRUE(clipY->value == "0" || clipY->value == "1");
        }
    }

    const std::string source = ReadText(
        RepositoryShaderRoot() / "PostProcess" /
        "OpaqueSceneColorPyramid.hlsl");
    EXPECT_NE(source.find("SourceIsFullResolution"), std::string::npos);
    EXPECT_NE(source.find("InputSceneColor.GetDimensions"),
              std::string::npos);
    EXPECT_NE(source.find("RVX_GetFullscreenTrianglePosition"),
              std::string::npos);
}

TEST(ShaderProgramCatalogValidation,
     CatalogCookWritesReadableContentAddressedV2Artifact)
{
    ScopedLog log;
    TemporaryDirectory temporary("rvx_shader_catalog_cook");
    const fs::path sourceRoot = temporary.Path() / "Source";
    const fs::path outputRoot = temporary.Path() / "Cooked";
    const fs::path catalogPath = temporary.Path() / "Programs.json";
    ASSERT_TRUE(WriteText(
        sourceRoot / "Test.ps.hlsl",
        "float4 PSMain() : SV_Target0 { return 1.0; }\n"));
    ASSERT_TRUE(WriteText(
        catalogPath,
        R"({"schema":"RVX_SHADER_PROGRAM_CATALOG","version":2,"programs":[{"asset":"Test.ps.hlsl","stage":"Pixel","entry":"PSMain","backends":["DX12"],"defines":[{"name":"QUALITY","value":"2"}]}]})"));

    const RVX::Tools::ShaderProgramCatalogCookResult result =
        RVX::Tools::CookShaderProgramCatalog(
            {catalogPath, sourceRoot, outputRoot, RVX::RHIBackendType::DX12},
            &RVX::Tests::CreateDeterministicShaderCompiler);
    ASSERT_TRUE(result.success) << result.error;
    ASSERT_EQ(result.catalogProgramCount, 1u);
    ASSERT_EQ(result.cookedProgramCount, 1u);
    ASSERT_EQ(result.outputPaths.size(), 1u);

    RVX::ShaderArtifact artifact;
    std::string error;
    ASSERT_TRUE(RVX::ReadShaderArtifactV2(
        result.outputPaths.front(), artifact, error)) << error;
    EXPECT_EQ(artifact.request.logicalAssetId, "Test.ps.hlsl");
    EXPECT_EQ(artifact.request.entryPoint, "PSMain");
    EXPECT_EQ(artifact.request.stage, RVX::RHIShaderStage::Pixel);
    EXPECT_EQ(artifact.request.backend, RVX::RHIBackendType::DX12);
    ASSERT_EQ(artifact.request.defines.size(), 1u);
    EXPECT_EQ(artifact.request.defines.front().name, "QUALITY");
    EXPECT_EQ(artifact.request.defines.front().value, "2");
    EXPECT_EQ(artifact.targetProfile, "ps_6_0");
    EXPECT_EQ(artifact.runtimeEntryPoint, "PSMain");
    EXPECT_FALSE(artifact.code.empty());
    EXPECT_TRUE(artifact.reflection.valid);
}

TEST(ShaderProgramCatalogValidation, InvalidCatalogFieldsFailClosed)
{
    TemporaryDirectory temporary("rvx_shader_catalog_invalid");
    const fs::path catalogPath = temporary.Path() / "Programs.json";
    ASSERT_TRUE(WriteText(
        catalogPath,
        R"({"schema":"RVX_SHADER_PROGRAM_CATALOG","version":2,"programs":[{"asset":"Test.hlsl","stage":"Pixel","entry":"PSMain","backends":["DX12"],"unexpected":true}]})"));
    std::vector<RVX::Tools::ShaderProgramCatalogEntry> entries;
    std::string error;
    EXPECT_FALSE(RVX::Tools::LoadShaderProgramCatalog(
        catalogPath, entries, error));
    EXPECT_FALSE(error.empty());
    EXPECT_TRUE(entries.empty());
}
