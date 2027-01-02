#include "Common/GpuTestUtils.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <memory>

namespace
{
    using namespace RVX;

    TEST(OpenGLSurfaceValidation, RepairSurfaceWaitsForActualWindowSize)
    {
        ASSERT_EQ(glfwInit(), GLFW_TRUE);
        struct GlfwGuard
        {
            ~GlfwGuard() { glfwTerminate(); }
        } glfw;

        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        std::unique_ptr<GLFWwindow, decltype(&glfwDestroyWindow)> window(
            glfwCreateWindow(320, 180, "RVX OpenGL resize", nullptr, nullptr),
            &glfwDestroyWindow);
        ASSERT_TRUE(window);
        int width = 0;
        int height = 0;
        glfwGetFramebufferSize(window.get(), &width, &height);
        ASSERT_GT(width, 0);
        ASSERT_GT(height, 0);

        RHIDeviceDesc desc;
        desc.initialSurface.platform = HAL::NativeSurfacePlatform::GLFW;
        desc.initialSurface.backendWindow = reinterpret_cast<uintptr_t>(window.get());
        desc.initialSurface.width = static_cast<uint32>(width);
        desc.initialSurface.height = static_cast<uint32>(height);
        desc.initialSurface.generation = 1;
        auto device = CreateRHIDevice(RHIBackendType::OpenGL, desc);
        RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::OpenGL);
        ASSERT_EQ(device->GetBackendType(), RHIBackendType::OpenGL);
        RHISwapChainDesc config;
        config.surface = desc.initialSurface;
        auto chain = device->CreateSwapChain(config);
        ASSERT_NE(chain.Get(), nullptr);
        EXPECT_EQ(chain->Resize(0, 0), RHISwapChainResizeResult::Retry);
        EXPECT_EQ(chain->GetWidth(), config.surface.width);

#if defined(_WIN32)
        // The owner has not resized the native client area. A proxy texture
        // alone must not establish this stale extent.
        EXPECT_EQ(chain->Resize(config.surface.width + 8, config.surface.height),
                  RHISwapChainResizeResult::Retry);
        EXPECT_EQ(chain->GetWidth(), config.surface.width);
#endif
        glfwSetWindowSize(window.get(), 448, 240);
        glfwPollEvents();
        glfwGetFramebufferSize(window.get(), &width, &height);
        ASSERT_GT(width, 0);
        ASSERT_GT(height, 0);
        ASSERT_NE(static_cast<uint32>(width), config.surface.width);
        ASSERT_EQ(chain->Resize(static_cast<uint32>(width), static_cast<uint32>(height)),
                  RHISwapChainResizeResult::Applied);
        ASSERT_NE(chain->GetCurrentBackBuffer(), nullptr);
        EXPECT_EQ(chain->GetCurrentBackBuffer()->GetWidth(), static_cast<uint32>(width));
        EXPECT_EQ(chain->GetCurrentBackBuffer()->GetHeight(), static_cast<uint32>(height));
        EXPECT_NE(chain->GetCurrentBackBufferView(), nullptr);
        EXPECT_TRUE(IsRHIPresentAccepted(chain->Present()));
        device->WaitIdle();
    }
}
