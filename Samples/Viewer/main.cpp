/** @file main.cpp @brief Shows one scene file, interactively or as a picture for comparison. */

#include "SceneFile.h"

#include "AssetImport/EnvironmentLoader.h"
#include "Core/Log.h"
#include "Engine/ECS/IWorldEcsRuntimeServices.h"
#include "Engine/Engine.h"
#include "EngineDevelopmentComposition/EngineDevelopmentComposition.h"
#include "Render/Policy/RenderPolicyTypes.h"
#include "Render/RenderSubsystem.h"
#include "Resource/ResourceSubsystem.h"
#include "Runtime/Input/InputSubsystem.h"
#include "Runtime/Window/WindowSubsystem.h"
#include "Scene/ECS/SceneEcsRuntime.h"
#include "World/World.h"

#include <charconv>
#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace RVX::Viewer
{
namespace
{
    using Clock = std::chrono::steady_clock;
    constexpr const char* WorldName = "Viewer";
    constexpr float32 FixedDeltaSeconds = 1.0f / 60.0f;

    struct Options
    {
        std::filesystem::path scene;
        std::filesystem::path capture;
        RHIBackendType backend = RHIBackendType::DX12;
        RenderPipelineRecipe pipeline = RenderPipelineRecipe::DeferredQuality;
        RenderGPUDrivenMode gpuDriven = RenderGPUDrivenMode::ForceDisabled;
        uint32 width = 1280;
        uint32 height = 720;
        uint32 loadSeconds = 60;
        bool validation = false;
    };

    constexpr const char* Usage =
        "RenderVerseViewer <scene.json> [options]\n"
        "  --capture <file.ppm>               save one frame and exit\n"
        "  --pipeline deferred|forward-plus\n"
        "  --render-path direct|gpu-driven\n"
        "  --backend dx12|vulkan\n"
        "  --size <width>x<height>\n"
        "  --load-seconds <n>                 give up when loading takes longer\n"
        "  --validation                       enable the graphics API checks\n"
        "\nHold the right mouse button to look around. W A S D Q E move, shift moves faster.\n";

    [[nodiscard]] uint32 ParseNumber(std::string_view text, std::string_view option)
    {
        uint32 value = 0;
        const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
        if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || value == 0)
            throw std::invalid_argument(std::string(option) + " needs a positive number");
        return value;
    }

    [[nodiscard]] Options ParseOptions(int argc, char** argv)
    {
        Options options;
        for (int index = 1; index < argc; ++index)
        {
            const std::string_view option = argv[index];
            if (!option.starts_with("--"))
            {
                if (!options.scene.empty())
                    throw std::invalid_argument("only one scene can be shown");
                options.scene = option;
                continue;
            }
            if (option == "--validation")
            {
                options.validation = true;
                continue;
            }
            if (index + 1 >= argc)
                throw std::invalid_argument(std::string(option) + " needs a value");
            const std::string_view value = argv[++index];
            const auto choose = [&](std::string_view first, std::string_view second)
            {
                if (value != first && value != second)
                    throw std::invalid_argument(std::string(option) + " must be " + std::string(first) + " or " +
                                                std::string(second));
                return value == first;
            };
            if (option == "--capture")
                options.capture = value;
            else if (option == "--pipeline")
                options.pipeline = choose("deferred", "forward-plus") ? RenderPipelineRecipe::DeferredQuality
                                                                      : RenderPipelineRecipe::ForwardStandard;
            else if (option == "--render-path")
                options.gpuDriven = choose("direct", "gpu-driven") ? RenderGPUDrivenMode::ForceDisabled
                                                                   : RenderGPUDrivenMode::ForceEnabled;
            else if (option == "--backend")
                options.backend = choose("dx12", "vulkan") ? RHIBackendType::DX12 : RHIBackendType::Vulkan;
            else if (option == "--load-seconds")
                options.loadSeconds = ParseNumber(value, option);
            else if (option == "--size")
            {
                const size_t cross = value.find('x');
                if (cross == value.npos)
                    throw std::invalid_argument("--size must look like 1280x720");
                options.width = ParseNumber(value.substr(0, cross), option);
                options.height = ParseNumber(value.substr(cross + 1), option);
            }
            else
                throw std::invalid_argument("unknown option " + std::string(option));
        }
        if (options.scene.empty())
            throw std::invalid_argument("no scene given");
        return options;
    }

    /** Lights shine along the negative Z axis of their entity. */
    [[nodiscard]] Quat AimAlong(const Vec3& direction)
    {
        const Vec3 helper = std::abs(direction.y) > 0.99f ? Vec3(1.0f, 0.0f, 0.0f) : Vec3(0.0f, 1.0f, 0.0f);
        const Vec3 right = normalize(cross(direction, helper));
        Mat4 rotation(1.0f);
        rotation[0] = Vec4(right, 0.0f);
        rotation[1] = Vec4(cross(right, direction), 0.0f);
        rotation[2] = Vec4(-direction, 0.0f);
        return Mat4ToQuat(rotation);
    }

    class Application
    {
    public:
        explicit Application(const Options& options) : m_options(options), m_engine(MakeDependencies()) {}

        ~Application()
        {
            if (!m_engine.IsInitialized())
                return;
            m_engine.DestroyWorld(WorldName);
            const auto deadline = Clock::now() + std::chrono::seconds(20);
            while (m_engine.GetWorld(WorldName) != nullptr && Clock::now() < deadline)
                Step();
            // Shutdown finishes over several ticks while the GPU releases its work.
            for (m_engine.Shutdown(); m_engine.IsInitialized() && Clock::now() < deadline; m_engine.Shutdown())
                Step();
        }

        Application(const Application&) = delete;
        Application& operator=(const Application&) = delete;

        void Run(const SceneFile& scene)
        {
            Start(scene);
            CreateScene(scene);
            Load();
            if (m_options.capture.empty())
                Show();
            else
                Capture(scene);
        }

    private:
        [[nodiscard]] static EngineRuntimeDependencies MakeDependencies()
        {
            return CreateDevelopmentEngineRuntimeDependencies();
        }

        void Start(const SceneFile& scene)
        {
            const bool capture = !m_options.capture.empty();
            m_title = scene.title + " - RenderVerseX";
            EngineConfig config;
            config.appName = m_title.c_str();
            config.windowWidth = m_options.width;
            config.windowHeight = m_options.height;
            config.renderRuntime.backendType = m_options.backend;
            config.renderRuntime.swapChain.vsync = !capture;
            config.renderRuntime.enableValidation = m_options.validation;
            config.initialRenderFrameSettings.pipelineRequest = {.recipe = m_options.pipeline,
                                                                .quality = RenderQualityTier::High};
            config.initialRenderFrameSettings.gpuCulling.mode = m_options.gpuDriven;
            config.initialRenderFrameSettings.postProcess = scene.postProcess;
            config.initialRenderFrameSettings.shadows = scene.shadows;
            config.initialRenderFrameSettings.rayTracing.enabled = false;
            config.resourceManager.asyncThreadCount = 4;
            m_engine.SetConfig(config);

            auto* window = m_engine.AddSubsystem<WindowSubsystem>();
            WindowConfig windowConfig;
            windowConfig.title = m_title.c_str();
            windowConfig.width = m_options.width;
            windowConfig.height = m_options.height;
            windowConfig.decorated = !capture;
            windowConfig.resizable = !capture;
            windowConfig.focusOnShow = !capture;
            windowConfig.graphicsApi = WindowGraphicsApi::None;
            window->SetConfig(windowConfig);
            m_engine.AddSubsystem<Resource::ResourceSubsystem>();
            m_input = m_engine.AddSubsystem<InputSubsystem>();
            m_render = m_engine.AddSubsystem<RenderSubsystem>();
            if (!m_engine.Initialize() || !m_engine.IsInitialized())
                throw std::runtime_error("the engine could not start, see the log");

            m_world = m_engine.CreateWorld(WorldName);
            if (m_world == nullptr)
                throw std::runtime_error("the world could not be created");
            m_engine.SetActiveWorld(m_world);
            m_services = m_engine.GetWorldEcsRuntimeServices(m_world);
            if (m_services == nullptr)
                throw std::runtime_error("the world offers no loading services");
        }

        template<typename... Fragments>
        void Spawn(const SceneECS::RuntimeEntityDesc& desc, const Fragments&... fragments)
        {
            auto transaction = m_world->GetSceneEcsRuntime().BeginSpawnTransaction();
            const auto entity = transaction.Create(desc);
            if (!entity.IsValid() || !(transaction.Add<Fragments>(entity, fragments) && ...) ||
                !transaction.Commit().IsApplied())
                throw std::runtime_error("an object of the scene could not be created");
        }

        void CreateScene(const SceneFile& scene)
        {
            auto& cameras = m_world->GetCameraService();
            m_camera = cameras.CreateMainCamera();
            m_position = scene.camera.position;
            m_forward = scene.camera.target - scene.camera.position;
            if (length(m_forward) < 1.0e-4f)
                throw std::runtime_error("the camera looks at its own position");
            // Crossing the whole view takes a few seconds in a small scene and in a large one.
            m_speed = length(m_forward) * 0.5f;
            m_forward = normalize(m_forward);
            const float32 aspect = static_cast<float32>(m_options.width) / static_cast<float32>(m_options.height);
            if (!cameras.SetPerspective(m_camera, radians(scene.camera.fovDegrees), aspect, scene.camera.nearPlane,
                                        scene.camera.farPlane) ||
                !PlaceCamera())
                throw std::runtime_error("the camera values are not usable");

            for (const SceneLight& light : scene.lights)
            {
                SceneECS::RuntimeEntityDesc desc;
                desc.localTransform.translation = light.position;
                desc.localTransform.rotation = AimAlong(light.direction);
                Spawn(desc, light.light, SceneECS::Visibility{});
            }
            if (scene.sky)
                Spawn({}, *scene.sky);

            const auto runtime = m_world->GetSceneEcsRuntime().GetSceneRuntimeId();
            std::string error;
            if (!scene.environment.empty())
            {
                ResourceSceneAdapters::EcsEnvironmentLoadDesc desc;
                desc.path = scene.environment.generic_string();
                desc.expectedSceneRuntimeId = runtime;
                Resource::ResourceLoadError problem;
                desc.preparationState = Resource::EnvironmentLoader::CreatePreparationState(
                    {.quality = Resource::HDRIBLQualityProfile::High, .maxRadiance = scene.environmentMaxBrightness},
                    desc.resourceOptions.importOptionsHash, problem);
                if (!desc.preparationState)
                    throw std::runtime_error("environment: " + problem.message);
                m_environment = m_services->RequestEnvironment(std::move(desc), error);
                if (!m_environment.IsValid())
                    throw std::runtime_error("environment: " + error);
            }
            for (const auto& path : scene.models)
            {
                ResourceSceneAdapters::EcsModelAssetLoadDesc desc;
                desc.path = path.generic_string();
                desc.expectedSceneRuntimeId = runtime;
                m_models.push_back(m_services->RequestModel(std::move(desc), error));
                if (!m_models.back().IsValid())
                    throw std::runtime_error(path.filename().string() + ": " + error);
            }
        }

        [[nodiscard]] bool PlaceCamera()
        {
            auto& cameras = m_world->GetCameraService();
            return cameras.SetPose(m_camera, {.position = m_position}) &&
                   cameras.LookAt(m_camera, m_position + m_forward);
        }

        void MoveCamera(float32 deltaSeconds)
        {
            const auto axis = [this](int positive, int negative)
            { return static_cast<float32>(m_input->IsKeyDown(positive) - m_input->IsKeyDown(negative)); };
            const Vec3 up(0.0f, 1.0f, 0.0f);
            if (m_input->IsMouseButtonDown(HAL::MouseButton::Right))
            {
                float32 x = 0.0f;
                float32 y = 0.0f;
                m_input->GetMouseDelta(x, y);
                constexpr float32 RadiansPerPixel = 0.003f;
                const float32 yaw = std::atan2(m_forward.z, m_forward.x) + x * RadiansPerPixel;
                const float32 pitch =
                    std::clamp(std::asin(m_forward.y) - y * RadiansPerPixel, radians(-89.0f), radians(89.0f));
                m_forward = Vec3(std::cos(pitch) * std::cos(yaw), std::sin(pitch), std::cos(pitch) * std::sin(yaw));
            }
            const Vec3 move = m_forward * axis(HAL::Key::W, HAL::Key::S) +
                              normalize(cross(m_forward, up)) * axis(HAL::Key::D, HAL::Key::A) +
                              up * axis(HAL::Key::E, HAL::Key::Q);
            const float32 speed = m_speed * (m_input->IsKeyDown(HAL::Key::LeftShift) ? 4.0f : 1.0f);
            m_position += move * speed * deltaSeconds;
            if (!PlaceCamera())
                throw std::runtime_error("the camera could not be moved");
        }

        /** Advance one frame. Loading and shutdown need time to pass, not just ticks. */
        void Step()
        {
            m_engine.Tick(FixedDeltaSeconds);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        [[nodiscard]] bool IsLoaded() const
        {
            if (m_environment.IsValid())
            {
                const auto status = m_services->GetEnvironmentStatus(m_environment);
                if (!status || status->IsTerminal())
                    throw std::runtime_error("environment: " + (status ? status->diagnostic : "request lost"));
                if (status->state != ResourceSceneAdapters::EcsEnvironmentLoadState::FullyResident)
                    return false;
            }
            for (const auto& model : m_models)
            {
                const auto status = m_services->GetModelStatus(model);
                if (!status || status->IsTerminal())
                    throw std::runtime_error("model: " + (status ? status->diagnostic : "request lost"));
                if (status->state != ResourceSceneAdapters::EcsSceneAssetLoadState::FullyResident)
                    return false;
            }
            return true;
        }

        void Load()
        {
            const auto start = Clock::now();
            while (!IsLoaded())
            {
                if (Clock::now() - start > std::chrono::seconds(m_options.loadSeconds))
                    throw std::runtime_error("loading did not finish in " + std::to_string(m_options.loadSeconds) +
                                             " seconds");
                if (m_engine.ShouldShutdown())
                    throw std::runtime_error("the window was closed while loading");
                Step();
            }
            std::cout << "loaded in "
                      << std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count()
                      << " ms\n";
        }

        void Show()
        {
            auto last = Clock::now();
            while (!m_engine.ShouldShutdown())
            {
                const auto now = Clock::now();
                const float32 deltaSeconds = std::min(std::chrono::duration<float32>(now - last).count(), 0.1f);
                last = now;
                MoveCamera(deltaSeconds);
                m_engine.Tick(deltaSeconds);
            }
        }

        /** Start from a clean history so that the picture does not depend on how long loading took. */
        void Capture(const SceneFile& scene)
        {
            if (!m_engine.ResetEffectFrameTime(1) || m_engine.RequestRenderTemporalReset() == 0)
                throw std::runtime_error("the frame history could not be reset");
            for (uint32 frame = 0; frame < scene.captureFrame; ++frame)
                TickAndPresent();

            constexpr uint64 RequestId = 1;
            RenderFrameCaptureRequest request;
            request.requestId = RequestId;
            request.kind = RenderFrameCaptureKind::Color;
            request.width = m_options.width;
            request.height = m_options.height;
            if (!m_engine.RequestRenderFrameCapture(request))
                throw std::runtime_error("the picture could not be requested");
            TickAndPresent();
            const auto deadline = Clock::now() + std::chrono::seconds(20);
            for (;;)
            {
                const auto snapshot = m_render->GetDiagnosticsSnapshot();
                if (snapshot.lastCapture.requestId == RequestId && snapshot.lastCapture.IsComplete())
                {
                    Save(snapshot.lastCapture);
                    const auto& policy = snapshot.frameFeatures.policy;
                    const bool usedGpuDriven = policy.executionReport.executedTier != GPUDrivenTier::Direct;
                    std::cout << "objects " << snapshot.sceneValues.objectCount << ", drawn by "
                              << GetGPUDrivenTierName(policy.executionReport.executedTier) << '\n';
                    if (usedGpuDriven != (m_options.gpuDriven == RenderGPUDrivenMode::ForceEnabled))
                        throw std::runtime_error("the requested render path was not used");
                    return;
                }
                if (Clock::now() > deadline)
                    throw std::runtime_error("the picture never arrived: " + snapshot.lastCapture.message);
                static_cast<void>(m_render->RequestCompletionPoll());
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }

        void TickAndPresent()
        {
            m_engine.Tick(FixedDeltaSeconds);
            const uint64 sequence = m_engine.GetRenderRuntimeDiagnostics().requiredSceneFrameSequence;
            const auto deadline = Clock::now() + std::chrono::seconds(20);
            while (m_render->GetDiagnosticsSnapshot().lastPresentedFrameSequence < sequence)
            {
                if (Clock::now() > deadline)
                    throw std::runtime_error("a frame was not presented");
                static_cast<void>(m_render->RequestCompletionPoll());
                std::this_thread::yield();
            }
        }

        void Save(const RenderFrameCaptureResult& picture) const
        {
            const bool rgba = picture.format == RHIFormat::RGBA8_UNORM || picture.format == RHIFormat::RGBA8_UNORM_SRGB;
            const bool bgra = picture.format == RHIFormat::BGRA8_UNORM || picture.format == RHIFormat::BGRA8_UNORM_SRGB;
            if ((!rgba && !bgra) || picture.width != m_options.width || picture.height != m_options.height)
                throw std::runtime_error("the picture has an unexpected format or size");
            std::string rgb;
            rgb.reserve(size_t{picture.width} * picture.height * 3);
            for (uint32 y = 0; y < picture.height; ++y)
            {
                const uint32 row = picture.originBottomLeft ? picture.height - 1 - y : y;
                const uint8* pixel = picture.bytes.data() + size_t{row} * picture.rowPitch;
                for (uint32 x = 0; x < picture.width; ++x, pixel += 4)
                {
                    rgb += static_cast<char>(pixel[rgba ? 0 : 2]);
                    rgb += static_cast<char>(pixel[1]);
                    rgb += static_cast<char>(pixel[rgba ? 2 : 0]);
                }
            }
            std::ofstream stream(m_options.capture, std::ios::binary);
            stream << "P6\n" << picture.width << ' ' << picture.height << "\n255\n";
            stream.write(rgb.data(), static_cast<std::streamsize>(rgb.size()));
            if (!stream.good())
                throw std::runtime_error("could not write " + m_options.capture.string());
        }

        const Options& m_options;
        std::string m_title;
        Engine m_engine;
        RenderSubsystem* m_render = nullptr;
        World* m_world = nullptr;
        IWorldEcsRuntimeServices* m_services = nullptr;
        InputSubsystem* m_input = nullptr;
        WorldECS::WorldEcsCameraRef m_camera;
        Vec3 m_position{0.0f};
        Vec3 m_forward{0.0f, 0.0f, -1.0f};
        float32 m_speed = 1.0f;
        ResourceSceneAdapters::EcsEnvironmentLoadRef m_environment;
        std::vector<ResourceSceneAdapters::EcsModelAssetLoadRef> m_models;
    };

    struct LogLifetime
    {
        LogLifetime() { Log::Initialize(); }
        ~LogLifetime() { Log::Shutdown(); }
    };
} // namespace
} // namespace RVX::Viewer

int main(int argc, char** argv)
{
    using namespace RVX::Viewer;
    Options options;
    try
    {
        options = ParseOptions(argc, argv);
    }
    catch (const std::exception& exception)
    {
        std::cerr << exception.what() << "\n\n" << Usage;
        return 2;
    }
    const LogLifetime log;
    try
    {
        SceneFile scene;
        std::string error;
        if (!LoadSceneFile(options.scene, "SceneCache", scene, error))
            throw std::runtime_error(error);
        // Report a problem before the shutdown, which can take a while.
        Application application(options);
        try
        {
            application.Run(scene);
            return 0;
        }
        catch (const std::exception& exception)
        {
            std::cerr << "RenderVerseViewer: " << exception.what() << std::endl;
            return 1;
        }
    }
    catch (const std::exception& exception)
    {
        std::cerr << "RenderVerseViewer: " << exception.what() << '\n';
        return 1;
    }
}
