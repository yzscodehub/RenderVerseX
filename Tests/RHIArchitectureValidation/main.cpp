#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace RVX::Tests
{
    namespace
    {
        std::string ReadSource(const std::filesystem::path& relativePath)
        {
            const std::filesystem::path resolvedPath =
                std::filesystem::path(RVX_SOURCE_DIR) / relativePath;
            std::ifstream stream(resolvedPath,
                                 std::ios::binary);
            EXPECT_TRUE(stream.is_open())
                << "Failed to read source file: " << resolvedPath.string();
            std::string source{std::istreambuf_iterator<char>(stream),
                               std::istreambuf_iterator<char>()};
            source.erase(std::remove(source.begin(), source.end(), '\r'),
                         source.end());
            return source;
        }
    } // namespace

    TEST(RHIContractValidation, MetalPresentationStaysInsideCommandBufferOwnership)
    {
        const std::string swapChain = ReadSource("Source/Runtime/RHI_Metal/Private/MetalSwapChain.mm");
        for (const char* forbidden : {"NSWindow", "NSView", "UIView", "contentView",
                                      "setWantsLayer:", "setLayer:",
                                      "[m_currentDrawable present]"})
        {
            EXPECT_EQ(swapChain.find(forbidden), std::string::npos) << forbidden;
        }
        EXPECT_NE(swapChain.find("SetPresentationDrawable"), std::string::npos);
        EXPECT_NE(swapChain.find("maximumDrawableCount = m_bufferCount"),
                  std::string::npos);

        const std::string commandContext =
            ReadSource("Source/Runtime/RHI_Metal/Private/MetalCommandContext.mm");
        const size_t present = commandContext.find("presentDrawable:");
        const size_t commit = commandContext.find("[m_commandBuffer commit]");
        ASSERT_NE(present, std::string::npos);
        ASSERT_NE(commit, std::string::npos);
        EXPECT_LT(present, commit);
    }

    TEST(RHIContractValidation, SwapChainFactoriesRejectFailedConstruction)
    {
        const std::string dx12Header =
            ReadSource("Source/Runtime/RHI_DX12/Private/DX12SwapChain.h");
        const std::string dx12Factory =
            ReadSource("Source/Runtime/RHI_DX12/Private/DX12SwapChain.cpp");
        const std::string metalHeader =
            ReadSource("Source/Runtime/RHI_Metal/Private/MetalSwapChain.h");
        const std::string metalFactory =
            ReadSource("Source/Runtime/RHI_Metal/Private/MetalDevice.mm");
        const std::string openGLHeader =
            ReadSource("Source/Runtime/RHI_OpenGL/Private/OpenGLSwapChain.h");
        const std::string openGLFactory =
            ReadSource("Source/Runtime/RHI_OpenGL/Private/OpenGLDevice.cpp");

        for (const std::string* header :
             {&dx12Header, &metalHeader, &openGLHeader})
        {
            EXPECT_NE(header->find("bool IsValid() const"),
                      std::string::npos);
        }
        for (const std::string* factory :
             {&dx12Factory, &metalFactory, &openGLFactory})
        {
            EXPECT_NE(factory->find("if (!swapChain->IsValid())"),
                      std::string::npos);
            EXPECT_NE(factory->find("return nullptr;"),
                      std::string::npos);
        }
    }

} // namespace RVX::Tests
