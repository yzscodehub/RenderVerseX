/**
 * @file main.cpp
 * @brief Thin real-backend lifecycle smoke for the M1 render runtime.
 */

#include "Common/GpuTestUtils.h"
#include "EngineDevelopmentComposition/EngineDevelopmentComposition.h"
#include "HAL/Window/IWindow.h"
#include "Render/RenderSubsystem.h"
#include "RenderContracts/RenderFramePacketV5.h"
#include "RenderContracts/RenderSceneUpdate.h"

#if defined(RVX_NATIVE_BACKEND_VULKAN)
#define GLFW_INCLUDE_VULKAN
#endif
#include <GLFW/glfw3.h>

#if defined(RVX_NATIVE_BACKEND_DX12)
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#elif defined(RVX_NATIVE_BACKEND_METAL)
#include "Apple/GLFWMetalLayerBridge.h"
#endif

#if defined(_WIN32)
#include <windows.h>
#ifdef CreateWindow
#undef CreateWindow
#endif
#endif

#include <gtest/gtest.h>

#include <chrono>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>

namespace RVX
{
namespace
{
    using namespace std::chrono_literals;
    using HAL::NativeSurfaceDesc;
    using HAL::NativeSurfacePlatform;
    using HAL::NativeSurfaceUpdateKind;

    [[nodiscard]] constexpr RHIBackendType RequiredBackend() noexcept
    {
#if defined(RVX_NATIVE_BACKEND_DX12)
        return RHIBackendType::DX12;
#elif defined(RVX_NATIVE_BACKEND_VULKAN)
        return RHIBackendType::Vulkan;
#elif defined(RVX_NATIVE_BACKEND_METAL)
        return RHIBackendType::Metal;
#else
#error NativeRenderLifecycleValidation requires a platform backend definition
#endif
    }

    [[nodiscard]] constexpr const char* BackendIdentifier(
        RHIBackendType backend) noexcept
    {
        switch (backend)
        {
            case RHIBackendType::DX11: return "DX11";
            case RHIBackendType::DX12: return "DX12";
            case RHIBackendType::Vulkan: return "Vulkan";
            case RHIBackendType::Metal: return "Metal";
            case RHIBackendType::OpenGL: return "OpenGL";
            case RHIBackendType::Auto: return "Auto";
            default: return "None";
        }
    }

    [[nodiscard]] bool IsSoftwareAdapterName(std::string adapterName)
    {
        for (char& character : adapterName)
        {
            character = static_cast<char>(
                std::tolower(static_cast<unsigned char>(character)));
        }
        constexpr const char* softwareTokens[] = {
            "software",
            "warp",
            "swiftshader",
            "lavapipe",
            "llvmpipe",
            "microsoft basic",
        };
        for (const char* token : softwareTokens)
        {
            if (adapterName.find(token) != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::string ReadEnvironmentVariable(const char* name)
    {
#if defined(_WIN32)
        char* value = nullptr;
        size_t length = 0;
        if (_dupenv_s(&value, &length, name) != 0 || value == nullptr)
        {
            return {};
        }
        std::string result(value);
        std::free(value);
        return result;
#else
        const char* value = std::getenv(name);
        return value != nullptr ? std::string(value) : std::string{};
#endif
    }

    [[nodiscard]] bool IsEnabledEnvironmentFlag(const char* name)
    {
        const std::string value = ReadEnvironmentVariable(name);
        return value == "1" || value == "true" || value == "TRUE";
    }

    class HiddenNativeWindow final
    {
    public:
        HiddenNativeWindow() = default;

        ~HiddenNativeWindow()
        {
            Shutdown();
        }

        HiddenNativeWindow(const HiddenNativeWindow&) = delete;
        HiddenNativeWindow& operator=(const HiddenNativeWindow&) = delete;

        [[nodiscard]] bool Initialize(uint32 width, uint32 height)
        {
#if defined(RVX_NATIVE_BACKEND_VULKAN)
            // The CI loader is supplied by vcpkg and may not be discoverable
            // under the host's default dynamic-library search paths. GLFW
            // must receive the linked loader before its first initialization.
            glfwInitVulkanLoader(vkGetInstanceProcAddr);
#endif
            if (glfwInit() != GLFW_TRUE)
            {
                return false;
            }
            m_glfwInitialized = true;
            glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
            glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
            glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
            m_window = glfwCreateWindow(
                static_cast<int>(width),
                static_cast<int>(height),
                "RenderVerseX M1 Native Lifecycle",
                nullptr,
                nullptr);
            return m_window != nullptr;
        }

        [[nodiscard]] NativeSurfaceDesc Capture(uint64 generation)
        {
            NativeSurfaceDesc surface;
            if (m_window == nullptr)
            {
                return surface;
            }

            int width = 0;
            int height = 0;
            glfwGetFramebufferSize(m_window, &width, &height);
            surface.width = static_cast<uint32>(width);
            surface.height = static_cast<uint32>(height);
            surface.contentScale = 1.0f;
            surface.generation = generation;
            surface.backendWindow =
                reinterpret_cast<uintptr_t>(m_window);

#if defined(RVX_NATIVE_BACKEND_DX12)
            surface.platform = NativeSurfacePlatform::Win32;
            surface.nativeWindow = reinterpret_cast<uintptr_t>(
                glfwGetWin32Window(m_window));
#elif defined(RVX_NATIVE_BACKEND_VULKAN)
            surface.platform = NativeSurfacePlatform::GLFW;
#elif defined(RVX_NATIVE_BACKEND_METAL)
            surface.platform = NativeSurfacePlatform::Cocoa;
            if (m_nativeLayer == 0U)
            {
                m_nativeLayer = HAL::AttachGLFWMetalLayer(
                    m_window, m_nativeWindow);
            }
            surface.nativeWindow = m_nativeWindow;
            surface.nativeLayer = m_nativeLayer;
#endif
            return surface;
        }

        void Resize(uint32 width, uint32 height)
        {
            glfwSetWindowSize(m_window,
                              static_cast<int>(width),
                              static_cast<int>(height));
            glfwPollEvents();
        }

        void PollEvents()
        {
            glfwPollEvents();
        }

    private:
        void Shutdown()
        {
#if defined(RVX_NATIVE_BACKEND_METAL)
            if (m_window != nullptr && m_nativeLayer != 0U)
            {
                HAL::DetachGLFWMetalLayer(m_window);
                m_nativeLayer = 0;
                m_nativeWindow = 0;
            }
#endif
            if (m_window != nullptr)
            {
                glfwDestroyWindow(m_window);
                m_window = nullptr;
            }
            if (m_glfwInitialized)
            {
                glfwTerminate();
                m_glfwInitialized = false;
            }
        }

        GLFWwindow* m_window = nullptr;
        bool m_glfwInitialized = false;
#if defined(RVX_NATIVE_BACKEND_METAL)
        uintptr_t m_nativeWindow = 0;
        uintptr_t m_nativeLayer = 0;
#endif
    };

    struct NativeFrameSet
    {
        std::unique_ptr<const RenderSceneUpdateBatch> sceneUpdate;
        std::unique_ptr<const RenderFramePacketV5> frame;

        [[nodiscard]] bool IsComplete() const noexcept
        {
            return sceneUpdate != nullptr && frame != nullptr;
        }
    };

    [[nodiscard]] NativeFrameSet MakePacket(
        uint64 sequence,
        const NativeSurfaceDesc& surface)
    {
        RenderSceneMutationAccumulator accumulator;
        accumulator.Begin(0, true);
        accumulator.UpsertSky(RenderSkySnapshot{});
        accumulator.UpsertEnvironment(RenderEnvironmentSnapshot{});

        RenderFrameHeaderV5 header;
        header.sequence = sequence;
        header.requiredSceneRevision = sequence;
        header.worldRevision = 1;
        header.temporalEpoch = 1;
        header.viewFamilyId = 1;
        header.surfaceGeneration = surface.generation;
        header.configurationRevision = 1;
        header.formatRevision = 1;
        header.simulationTick = sequence - 1;
        header.deterministicSeed =
            (0x85ebca6bU ^ static_cast<uint32>(sequence)) | 1U;
        header.outputWidth = surface.width;
        header.outputHeight = surface.height;
        RenderViewSnapshot view;
        view.identity = {
            .sceneRuntimeId = 1,
            .cameraEntityPacked = 1,
            .subViewIndex = 0,
        };
        view.cameraCutRevision = 1;
        view.viewportWidth = surface.width;
        view.viewportHeight = surface.height;
        RenderExtractionDiagnostics extraction;
        extraction.complete = true;
        NativeFrameSet result;
        result.sceneUpdate =
            std::make_unique<const RenderSceneUpdateBatch>(
                accumulator.Build(sequence));
        result.frame = RenderFramePacketV5::Create(
            header,
            view,
            RenderFrameSettings{},
            RenderFrameCaptureRequest{},
            extraction);
        return result;
    }

    template <typename Predicate>
    [[nodiscard]] bool WaitUntil(HiddenNativeWindow& window,
                                 Predicate&& predicate,
                                 std::chrono::seconds timeout = 30s)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (std::invoke(predicate))
            {
                return true;
            }
            window.PollEvents();
            std::this_thread::sleep_for(1ms);
        }
        return std::invoke(predicate);
    }

    [[nodiscard]] std::string JsonEscape(const std::string& value)
    {
        std::string escaped;
        escaped.reserve(value.size());
        for (const char character : value)
        {
            switch (character)
            {
                case '\\':
                    escaped += "\\\\";
                    break;
                case '"':
                    escaped += "\\\"";
                    break;
                case '\n':
                    escaped += "\\n";
                    break;
                case '\r':
                    escaped += "\\r";
                    break;
                case '\t':
                    escaped += "\\t";
                    break;
                default:
                    escaped += character;
                    break;
            }
        }
        return escaped;
    }

    [[nodiscard]] bool WriteEvidence(
        const RenderDiagnosticsSnapshot& diagnostics,
        const RenderShutdownResult& shutdown,
        uint64 mainThreadIdentityHash,
        uint64 startupDurationMs,
        uint64 shutdownDurationMs,
        bool softwareAdapterAllowed)
    {
        const std::string reportPath =
            ReadEnvironmentVariable("RVX_NATIVE_LIFECYCLE_REPORT");
        if (reportPath.empty())
        {
            return true;
        }

        const std::filesystem::path path(reportPath);
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        if (error)
        {
            return false;
        }

        std::ofstream stream(path, std::ios::trunc);
        if (!stream)
        {
            return false;
        }
        stream << "{\n"
               << "  \"schema\": \"RVX.M1.NativeRenderLifecycle\",\n"
               << "  \"schemaVersion\": 2,\n"
               << "  \"status\": \"passed\",\n"
               << "  \"requestedBackend\": \""
               << JsonEscape(RVX_NATIVE_REQUIRED_BACKEND) << "\",\n"
               << "  \"actualBackend\": \""
               << JsonEscape(BackendIdentifier(diagnostics.backend)) << "\",\n"
               << "  \"backendFallback\": "
               << (diagnostics.backend != RequiredBackend() ? "true" : "false")
               << ",\n"
               << "  \"softwareAdapterAllowed\": "
               << (softwareAdapterAllowed ? "true" : "false") << ",\n"
               << "  \"softwareAdapter\": "
               << (IsSoftwareAdapterName(diagnostics.adapterName)
                       ? "true"
                       : "false")
               << ",\n"
               << "  \"adapterName\": \""
               << JsonEscape(diagnostics.adapterName) << "\",\n"
               << "  \"driverVersion\": \""
               << JsonEscape(diagnostics.driverVersion) << "\",\n"
               << "  \"mainThreadIdentityHash\": "
               << mainThreadIdentityHash << ",\n"
               << "  \"renderThreadIdentityHash\": "
               << diagnostics.renderThreadIdentityHash << ",\n"
               << "  \"surfaceGeneration\": "
               << diagnostics.surfaceGeneration << ",\n"
               << "  \"lastPresentedFrameSequence\": "
               << diagnostics.lastPresentedFrameSequence << ",\n"
               << "  \"resizeAcceptedCount\": "
               << diagnostics.resizeAcceptedCount << ",\n"
               << "  \"shutdownCode\": "
               << static_cast<uint32>(shutdown.code) << ",\n"
               << "  \"startupDurationMs\": " << startupDurationMs << ",\n"
               << "  \"shutdownDurationMs\": " << shutdownDurationMs << "\n"
               << "}\n";
        return stream.good();
    }

#if defined(_WIN32)
    namespace
    {
        struct WindowOrder
        {
            HWND anchor = nullptr;
            HWND background = nullptr;
            bool sawAnchor = false;
            bool sawBackground = false;

            static BOOL CALLBACK Observe(HWND handle, LPARAM parameter)
            {
                auto& state = *reinterpret_cast<WindowOrder*>(parameter);
                if (handle == state.anchor)
                    state.sawAnchor = true;
                if (handle == state.background)
                {
                    state.sawBackground = true;
                    return FALSE;
                }
                return TRUE;
            }
        };
    }

    TEST(NativeRenderLifecycleValidation, BackgroundWindowStaysBelowOtherWindows)
    {
        // Only observe our own two HWNDs. The user may switch applications
        // during the test. Never activate or restore any foreground window.
        struct Marker
        {
            HWND handle = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                L"STATIC", L"RVX order marker", WS_POPUP, 0, 0, 16, 16,
                nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
            ~Marker() { if (handle) ::DestroyWindow(handle); }
        } marker;
        ASSERT_NE(marker.handle, nullptr);
        ASSERT_TRUE(::SetWindowPos(marker.handle, HWND_BOTTOM, 0, 0, 0, 0,
            SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOMOVE | SWP_NOOWNERZORDER));
        for (bool decorated : {false, true})
        {
            HAL::WindowDesc desc;
            desc.title = "RenderVerseX background surface validation";
            desc.width = 160;
            desc.height = 96;
            desc.decorated = decorated;
            desc.focusOnShow = false;
            auto window = HAL::CreateWindow(desc);
            ASSERT_TRUE(window);
            HWND handle = static_cast<HWND>(window->GetNativeHandle());
            ASSERT_TRUE(::IsWindow(handle));
            const auto verify = [&]()
            {
                EXPECT_TRUE(::IsWindowVisible(handle));
                EXPECT_FALSE(::IsIconic(handle));
                EXPECT_EQ(::GetWindowLongPtrW(handle, GWL_EXSTYLE) & WS_EX_TOPMOST, 0);
                EXPECT_NE(::GetForegroundWindow(), handle);
                EXPECT_NE(::GetFocus(), handle);
                EXPECT_NE(::GetActiveWindow(), handle);
                WindowOrder order{marker.handle, handle};
                ::EnumWindows(WindowOrder::Observe, reinterpret_cast<LPARAM>(&order));
                EXPECT_TRUE(order.sawBackground);
                EXPECT_TRUE(order.sawAnchor);
            };
            verify();
            window->PollEvents();
            verify();
            uint32 width = 0, height = 0;
            window->GetFramebufferSize(width, height);
            ASSERT_GT(width, 0u);
            ASSERT_GT(height, 0u);
            ASSERT_TRUE(window->RequestResize(216, 128));
            window->PollEvents();
            uint32 resizedWidth = 0, resizedHeight = 0;
            window->GetFramebufferSize(resizedWidth, resizedHeight);
            EXPECT_GT(resizedWidth, width);
            EXPECT_GT(resizedHeight, height);
            verify();
        }
    }
#endif

    TEST(NativeRenderLifecycleValidation,
         RequiredBackendPresentsResizesAndStops)
    {
        constexpr uint32 initialWidth = 80;
        constexpr uint32 initialHeight = 64;
        constexpr uint32 resizedWidth = 96;
        constexpr uint32 resizedHeight = 72;
        const uint64 mainThreadIdentityHash =
            static_cast<uint64>(
                std::hash<std::thread::id>{}(std::this_thread::get_id()));

        HiddenNativeWindow window;
        ASSERT_TRUE(window.Initialize(initialWidth, initialHeight));
        const NativeSurfaceDesc initialSurface = window.Capture(1);
        ASSERT_TRUE(IsNativeSurfaceValidFor(initialSurface, RequiredBackend()));

        RenderRuntimeConfig config;
        config.backendType = RequiredBackend();
        config.swapChain.vsync = false;
        config.enableValidation = false;
        config.enableGPUValidation = false;
        config.allowSoftwareAdapter =
            IsEnabledEnvironmentFlag(
                "RVX_NATIVE_ALLOW_SOFTWARE_ADAPTER");

        RenderSubsystem render;
        render.Configure(
            config,
            initialSurface,
            CreateDevelopmentShaderProgramProviderFactory());
        const auto startupBegin = std::chrono::steady_clock::now();
        ASSERT_NO_THROW(render.Initialize());
        const uint64 startupDurationMs = static_cast<uint64>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - startupBegin)
                .count());
        ASSERT_TRUE(render.IsReady());

        NativeFrameSet firstPacket =
            MakePacket(1, initialSurface);
        ASSERT_TRUE(firstPacket.IsComplete());
        ASSERT_EQ(render.TryPublishFrameSet(
                      std::move(firstPacket.sceneUpdate),
                      std::move(firstPacket.frame)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(WaitUntil(window, [&]() {
            return render.GetDiagnosticsSnapshot()
                       .lastPresentedFrameSequence >= 1U;
        }));

#if defined(RVX_NATIVE_BACKEND_DX12)
        // Opt-in desktop exercise. The host pauses publication while iconic.
        // A hidden flip-model window need not return DXGI_STATUS_OCCLUDED.
        if (IsEnabledEnvironmentFlag("RVX_NATIVE_TEST_MINIMIZE"))
        {
            const auto hwnd = reinterpret_cast<HWND>(initialSurface.nativeWindow);
            // The raw GLFW fixture bypasses HAL. Park it before its first
            // show so the restore animation cannot cover another application.
            RECT saved{};
            ASSERT_TRUE(::GetWindowRect(hwnd, &saved));
            const int left = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
            constexpr UINT background = SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOOWNERZORDER;
            ASSERT_TRUE(::SetWindowPos(hwnd, HWND_BOTTOM, left - (saved.right - saved.left) - 64,
                                       saved.top, 0, 0, background));
            ShowWindow(hwnd, SW_SHOWMINNOACTIVE);
            ASSERT_TRUE(WaitUntil(window, [&]() { return IsIconic(hwnd) != FALSE; }, 5s));
            EXPECT_EQ(render.GetDiagnosticsSnapshot().lastPresentedFrameSequence, 1U);
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            ASSERT_TRUE(WaitUntil(window, [&]() {
                return !IsIconic(hwnd) && IsWindowVisible(hwnd);
            }, 5s));
            RECT restored{};
            ASSERT_TRUE(::GetWindowRect(hwnd, &restored));
            EXPECT_LE(restored.right, left);
            EXPECT_NE(::GetForegroundWindow(), hwnd);
            ASSERT_TRUE(::SetWindowPos(hwnd, HWND_BOTTOM, saved.left, saved.top, 0, 0, background));
            EXPECT_NE(::GetForegroundWindow(), hwnd);
            EXPECT_NE(::GetFocus(), hwnd);
            EXPECT_EQ(render.GetDiagnosticsSnapshot().lastPresentedFrameSequence, 1U);
            RecordProperty("desktopMinimizeRestore", "observed");
        }
#endif
        window.Resize(resizedWidth, resizedHeight);
        NativeSurfaceDesc resizedSurface;
        ASSERT_TRUE(WaitUntil(window, [&]() {
            resizedSurface = window.Capture(2);
            return resizedSurface.width > 0U &&
                   resizedSurface.height > 0U &&
                   (resizedSurface.width != initialSurface.width ||
                    resizedSurface.height != initialSurface.height);
        }));
        ASSERT_TRUE(IsNativeSurfaceValidFor(resizedSurface, RequiredBackend()));
        ASSERT_EQ(HAL::ClassifyNativeSurfaceUpdate(initialSurface, resizedSurface),
                  NativeSurfaceUpdateKind::Resize);
        const RenderResizeResult resize =
            render.RequestResize(resizedSurface);
        ASSERT_TRUE(resize.code == RenderResizeCode::Accepted ||
                    resize.code == RenderResizeCode::CoalescedOlder);
        ASSERT_TRUE(WaitUntil(window, [&]() {
            return render.GetDiagnosticsSnapshot().surfaceGeneration == 2U;
        }));

        NativeFrameSet secondPacket =
            MakePacket(2, resizedSurface);
        ASSERT_TRUE(secondPacket.IsComplete());
        ASSERT_EQ(render.TryPublishFrameSet(
                      std::move(secondPacket.sceneUpdate),
                      std::move(secondPacket.frame)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(WaitUntil(window, [&]() {
            return render.GetDiagnosticsSnapshot()
                       .lastPresentedFrameSequence >= 2U;
        }));

        const auto shutdownBegin = std::chrono::steady_clock::now();
        render.Deinitialize();
        const uint64 shutdownDurationMs = static_cast<uint64>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - shutdownBegin)
                .count());
        const RenderShutdownResult shutdown =
            render.GetLastShutdownResult();
        const RenderDiagnosticsSnapshot diagnostics =
            render.GetDiagnosticsSnapshot();

        EXPECT_EQ(shutdown.code, RenderShutdownCode::Completed);
        EXPECT_EQ(diagnostics.lifecycle, RenderLifecycleState::Stopped);
        EXPECT_EQ(diagnostics.backend, RequiredBackend());
        EXPECT_FALSE(diagnostics.adapterName.empty());
        EXPECT_NE(diagnostics.renderThreadIdentityHash, 0U);
        EXPECT_NE(diagnostics.renderThreadIdentityHash,
                  mainThreadIdentityHash);
        EXPECT_EQ(diagnostics.surfaceGeneration, 2U);
        EXPECT_GE(diagnostics.resizeAcceptedCount, 1U);
        EXPECT_EQ(diagnostics.lastPresentedFrameSequence, 2U);
        ASSERT_FALSE(::testing::Test::HasFailure());
        ASSERT_TRUE(WriteEvidence(diagnostics,
                                  shutdown,
                                  mainThreadIdentityHash,
                                  startupDurationMs,
                                  shutdownDurationMs,
                                  config.allowSoftwareAdapter));
    }
} // namespace
} // namespace RVX
