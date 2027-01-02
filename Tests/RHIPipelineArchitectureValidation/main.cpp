#include <gtest/gtest.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace RVX::Tests
{
    namespace
    {
        std::string ReadTextFile(
            const std::filesystem::path& path)
        {
            std::ifstream file(path);
            std::ostringstream stream;
            stream << file.rdbuf();
            return stream.str();
        }
    } // namespace

    TEST(RHIPipelineValidation,
         PrimaryBackendsConsumeSharedVertexTranslation)
    {
        const std::filesystem::path sourceRoot =
            std::filesystem::path(RVX_SOURCE_DIR) / "Source" / "Runtime";
        const std::array<std::filesystem::path, 3> backendSources = {
            sourceRoot / "RHI_DX12" / "Private" / "DX12Pipeline.cpp",
            sourceRoot / "RHI_Vulkan" / "Private" /
                "VulkanPipeline.cpp",
            sourceRoot / "RHI_Metal" / "Private" / "MetalPipeline.mm",
        };

        for (const std::filesystem::path& path : backendSources)
        {
            const std::string source = ReadTextFile(path);
            ASSERT_FALSE(source.empty()) << path.string();
            EXPECT_NE(
                source.find("BuildRHIVertexInputTranslation"),
                std::string::npos)
                << path.string();
        }
    }

} // namespace RVX::Tests
