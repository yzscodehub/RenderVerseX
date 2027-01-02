/**
 * @file Engine.cpp
 * @brief Engine-owned pure ECS runtime and render composition lifecycle.
 */

#include "Engine/Engine.h"

#include "ECS/EcsRenderRuntimeComposition.h"
#include "ECS/WorldEcsRuntimeComposition.h"
#include "Modules/ModuleHost.h"
#include "Core/Job/JobSystem.h"
#include "Core/Log.h"
#include "Particle/ECS/ParticleEcsRuntimeGateway.h"
#include "Render/RenderSubsystem.h"
#include "RenderContracts/RenderFrameValidation.h"
#include "Resource/ResourceSubsystem.h"
#include "Runtime/Time/Time.h"
#include "Runtime/Window/WindowSubsystem.h"
#include "Water/ECS/WaterEcsRuntimeGateway.h"
#include "World/World.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <limits>
#include <optional>
#include <thread>
#include <utility>

namespace RVX
{
Engine* Engine::s_instance = nullptr;

namespace
{
    [[nodiscard]] bool IsTerminalRenderShutdown(RenderShutdownCode code) noexcept
    {
        return code == RenderShutdownCode::None ||
               code == RenderShutdownCode::Completed ||
               code == RenderShutdownCode::AlreadyStopped;
    }

    [[nodiscard]] uint32 ComputeRequestedFixedSteps(float64 accumulator, float64 fixedDeltaSeconds,
                                                    uint32 maxSteps) noexcept
    {
        if (!std::isfinite(accumulator) || !std::isfinite(fixedDeltaSeconds) || fixedDeltaSeconds <= 0.0 ||
            maxSteps == 0)
        {
            return 0;
        }

        const float64 available = std::floor(accumulator / fixedDeltaSeconds);
        if (available <= 0.0)
        {
            return 0;
        }

        const float64 bounded = std::min(
            available,
            std::min(static_cast<float64>(maxSteps), static_cast<float64>(std::numeric_limits<uint32>::max())));
        return static_cast<uint32>(bounded);
    }

    [[nodiscard]] bool IsValidFrameTime(float32 deltaTime,
                                        float64 absoluteTimeSeconds) noexcept
    {
        return std::isfinite(deltaTime) && deltaTime >= 0.0f &&
               std::isfinite(absoluteTimeSeconds) &&
               absoluteTimeSeconds >= 0.0 &&
               absoluteTimeSeconds <= static_cast<float64>(
                   std::numeric_limits<float32>::max());
    }
} // namespace

Engine::Engine(EngineRuntimeDependencies dependencies)
    : m_runtimeDependencies(std::move(dependencies)), m_modules(std::make_unique<ModuleHost>())
{
    if (s_instance == nullptr)
    {
        s_instance = this;
    }
}

Engine::~Engine()
{
    // Shutdown itself pumps the dependencies needed by Worlds and Render.
    // Do not dispatch regular deferred events from a partially torn-down host.
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + m_config.renderRuntime.shutdownWatchdog;
    auto delay = 1ms;
    while (m_initialized || m_initializationRollbackPending)
    {
        const auto remaining = m_worlds.size();
        Shutdown();
        if ((!m_initialized && !m_initializationRollbackPending) || Clock::now() >= deadline)
        {
            break;
        }
        if (m_worlds.size() < remaining)
        {
            // The next publisher already owns the slot. Give it a turn immediately.
            delay = 1ms;
            continue;
        }
        std::this_thread::sleep_until(std::min(deadline, Clock::now() + delay));
        delay = std::min(delay * 2, 16ms);
        if (Clock::now() >= deadline)
        {
            break;
        }
    }

    // A timeout is never a substitute for World removal or backend confirmation.
    RVX_ASSERT_MSG(!m_initialized && !m_initializationRollbackPending && m_worlds.empty(),
                   "Engine shutdown watchdog expired: {} Worlds remain, rollback pending={}, render code={}",
                   m_worlds.size(), m_initializationRollbackPending,
                   static_cast<uint32>(m_lastShutdownDiagnostics.render.code));
    m_ecsRenderComposition.reset();
    if (s_instance == this)
    {
        s_instance = nullptr;
    }
}

Engine* Engine::Get()
{
    return s_instance;
}

bool Engine::Initialize()
{
    Diagnostics::TraceSpan startupSpan = Diagnostics::BeginTraceSpan(
        m_config.startupTraceContext,
        "EngineInitialize",
        {{"appName", m_config.appName != nullptr ? m_config.appName : ""}});
    if (m_initialized)
    {
        RVX_CORE_WARN("Engine already initialized");
        startupSpan.SetAttribute("result", "already-initialized");
        return true;
    }
    if (m_initializationRollbackPending && !RollbackFailedInitialization())
    {
        RVX_CORE_ERROR("Cannot initialize while the prior ECS render rollback remains incomplete");
        startupSpan.SetAttribute("result", "rollback-pending");
        return false;
    }

    m_lastRenderShutdownResult = {};
    m_resourceSubsystemStarted = false;
    const auto fail = [&](const char* reason)
    {
        static_cast<void>(RollbackFailedInitialization());
        startupSpan.SetAttribute("result", reason);
        return false;
    };

    if (m_config.effectDeterministicSeed == 0)
    {
        RVX_CORE_ERROR("Engine requires a non-zero deterministic effect seed");
        return fail("invalid-effect-seed");
    }
    if (GetSubsystem<RenderSubsystem>() != nullptr &&
        !IsValidRenderFrameSettings(m_config.initialRenderFrameSettings))
    {
        RVX_CORE_ERROR("Engine requires valid initial render frame settings");
        return fail("invalid-render-frame-settings");
    }

    // A missing module is a mistake in the application. Say so before anything starts.
    std::string moduleError;
    if (!m_modules->Register(moduleError))
    {
        RVX_CORE_ERROR("{}", moduleError);
        return fail("module-registration-failed");
    }

    const char* stage = "runtime-initialization-failed";
    try
    {
        RVX_CORE_INFO("=== RenderVerseX Engine Initializing ===");
        Diagnostics::RecordTraceInstant(m_config.startupTraceContext, "Engine.Time.Initialize");
        Time::Initialize();

        if (m_config.enableJobSystem && !JobSystem::Get().IsInitialized())
        {
            stage = "job-system-initialization-failed";
            Diagnostics::RecordTraceInstant(
                m_config.startupTraceContext,
                "Engine.JobSystem.Initialize",
                {{"workerCount", std::to_string(m_config.jobWorkerCount)}});
            // Startup is serialized on the owner thread. Claim the cold pool before
            // Initialize so an exception after pool creation also unwinds it.
            m_ownsJobSystem = true;
            JobSystem::Get().Initialize(m_config.jobWorkerCount);
        }

        stage = "subsystem-initialization-failed";
        if (!InitializeSubsystems())
        {
            RVX_CORE_ERROR("=== RenderVerseX Engine Initialization Failed ===");
            return fail(stage);
        }

        // Both animation owners share the initialized Resource manager and must
        // outlive all per-World bridges.
        Resource::ResourceSubsystem* resources = GetSubsystem<Resource::ResourceSubsystem>();
        if (resources != nullptr)
        {
            stage = "animation-service-construction-failed";
            m_ecsAnimationAssetService =
                std::make_shared<AnimationSceneAdapters::EcsAnimationAssetService>(*resources);
            m_resourceAnimationEvaluator =
                std::make_shared<AnimationSceneAdapters::ResourceAnimationEcsEvaluator>(
                    m_ecsAnimationAssetService->CreateResolver());
        }

        if (resources == nullptr || !resources->GetManager().IsInitialized())
        {
            RVX_CORE_WARN(
                "ECS feature runtime gateways are unavailable because ResourceSubsystem is not active; World creation will fail closed.");
        }
        else
        {
            stage = "feature-gateway-construction-failed";
            m_particleEcsGateway = std::make_unique<Particle::ParticleEcsRuntimeGateway>(
                resources->GetManager(), resources);
            m_waterEcsGateway = std::make_unique<Water::WaterEcsRuntimeGateway>();
        }

        stage = "module-start-failed";
        if (!m_modules->Start(moduleError))
        {
            RVX_CORE_ERROR("{}", moduleError);
            return fail(stage);
        }
    }
    catch (const std::exception& exception)
    {
        RVX_CORE_ERROR("Engine startup failed ({}): {}", stage, exception.what());
        return fail(stage);
    }
    catch (...)
    {
        RVX_CORE_ERROR("Engine startup failed ({}) with an unknown exception", stage);
        return fail(stage);
    }

    m_initialized = true;
    m_initializationRollbackPending = false;
    m_shouldShutdown = false;
    m_frameNumber = 0;
    m_compatibilityElapsedTimeSeconds = 0.0;
    m_lastFrameAbsoluteTimeSeconds = 0.0;
    m_effectSimulationTick = 0;
    m_effectSimulationSeconds = 0.0;
    m_effectDeterministicSeed = m_config.effectDeterministicSeed;
    RVX_CORE_INFO("=== RenderVerseX Engine Initialized ===");
    startupSpan.SetAttribute("result", "initialized");
    return true;
}

void Engine::Tick()
{
    Time::Update();
    const float32 deltaTime = Time::DeltaTime();
    const float64 absoluteTimeSeconds = Time::ElapsedTime();
    if (!m_initialized ||
        !IsValidFrameTime(deltaTime, absoluteTimeSeconds))
    {
        return;
    }
    TickFrame(deltaTime, absoluteTimeSeconds);
}

void Engine::Tick(float deltaTime)
{
    if (!m_initialized || !std::isfinite(deltaTime) || deltaTime < 0.0f)
    {
        return;
    }

    const float64 absoluteTimeSeconds =
        m_compatibilityElapsedTimeSeconds + static_cast<float64>(deltaTime);
    if (!IsValidFrameTime(deltaTime, absoluteTimeSeconds))
    {
        return;
    }

    TickFrame(deltaTime, absoluteTimeSeconds);
    m_compatibilityElapsedTimeSeconds = absoluteTimeSeconds;
}

void Engine::TickFixed(float32 deltaTime, float64 absoluteTimeSeconds)
{
    if (!m_initialized ||
        !IsValidFrameTime(deltaTime, absoluteTimeSeconds))
    {
        return;
    }

    TickFrame(deltaTime, absoluteTimeSeconds);
}

void Engine::TickFixed(float32 deltaTime, float64 absoluteTimeSeconds, IFramePublicationGate& gate)
{
    if (!m_initialized || !IsValidFrameTime(deltaTime, absoluteTimeSeconds))
    {
        return;
    }

    TickFrame(deltaTime, absoluteTimeSeconds, &gate);
}

void Engine::TickFrame(float32 deltaTime, float64 absoluteTimeSeconds,
                       IFramePublicationGate* gate)
{
    RVX_ASSERT(IsValidFrameTime(deltaTime, absoluteTimeSeconds));

    EventBus::Get().ProcessDeferredEvents();
    TickSubsystems(deltaTime);
    TickWorlds(deltaTime);
    RenderAfterWorlds(deltaTime,
                      absoluteTimeSeconds,
                      m_effectSimulationTick,
                      m_effectSimulationSeconds,
                      m_effectDeterministicSeed,
                      gate);
    FinalizeDestroyRequestedWorlds(deltaTime);

    if (auto* window = GetSubsystem<WindowSubsystem>(); window != nullptr && window->ShouldClose())
    {
        RequestShutdown();
    }
    m_lastFrameAbsoluteTimeSeconds = absoluteTimeSeconds;
    if (m_effectSimulationTick != std::numeric_limits<uint64>::max())
    {
        ++m_effectSimulationTick;
    }
    const float64 nextEffectSimulationSeconds =
        m_effectSimulationSeconds + static_cast<float64>(deltaTime);
    if (std::isfinite(nextEffectSimulationSeconds))
    {
        m_effectSimulationSeconds = nextEffectSimulationSeconds;
    }
    ++m_frameNumber;
}

void Engine::TickWithoutRender()
{
    Tick();
}

void Engine::TickWithoutRender(float deltaTime)
{
    // The ECS path has no alternate direct-render owner.  Its publication is
    // also the only route by which Render can acknowledge a World-removal
    // proof, so this simulation-oriented entry point must keep it moving.
    Tick(deltaTime);
}

void Engine::Shutdown()
{
    if (!m_initialized)
    {
        if (m_initializationRollbackPending)
        {
            static_cast<void>(RollbackFailedInitialization());
        }
        return;
    }

    RVX_CORE_INFO("=== RenderVerseX Engine Shutting Down ===");
    m_shouldShutdown = true;

    EngineShutdownDiagnostics shutdown;
    shutdown.available = true;
    shutdown.initializationAttempted = true;
    shutdown.initializationSucceeded = true;
    shutdown.frameNumber = m_frameNumber;
    shutdown.worldCountBeforeShutdown = m_worlds.size();
    shutdown.subsystemCount = m_subsystems.GetCount();

    // World compositions remain live with Resource and Render.  A failed
    // drain intentionally retains all state so a later owner-thread Tick or
    // Shutdown retry can publish the exact active frozen snapshot again.
    const bool deviceLostBeforeWorldDrain = !m_worlds.empty() && m_ecsRenderComposition &&
                                            m_ecsRenderComposition->IsRenderDeviceLost();
    if (deviceLostBeforeWorldDrain)
    {
        // Close Render before the World attempts to admit more presentation-dependent
        // retirements. Resource owners can then consume terminal backend proof.
        if (m_ecsRenderComposition->TryDrainDeviceLostRender())
        {
            ShutdownWorlds();
        }
        shutdown.render = m_ecsRenderComposition->GetStats().lastShutdownResult;
    }
    else
    {
        ShutdownWorlds();
    }
    if (!deviceLostBeforeWorldDrain && !m_worlds.empty() && m_ecsRenderComposition)
    {
        // Removing a World needs scene updates to reach Render. Without a surface or
        // a device there are none, so stop Render and let that retire the rest.
        const bool deviceLost = m_ecsRenderComposition->IsRenderDeviceLost();
        if (deviceLost || m_ecsRenderComposition->IsPresentationSurfaceUnavailable())
        {
            const bool drained = deviceLost ? m_ecsRenderComposition->TryDrainDeviceLostRender()
                                            : m_ecsRenderComposition->TryDrainUnavailablePresentation();
            if (drained)
            {
                ShutdownWorlds();
            }
            shutdown.render = m_ecsRenderComposition->GetStats().lastShutdownResult;
        }
    }
    shutdown.worldCountAfterShutdown = m_worlds.size();
    shutdown.activeWorldCleared = m_activeWorld == nullptr;
    if (!m_worlds.empty())
    {
        shutdown.clean = false;
        m_lastShutdownDiagnostics = std::move(shutdown);
        RVX_CORE_WARN("Engine shutdown is awaiting {} ECS World drain(s)", m_worlds.size());
        return;
    }

    if (m_ecsRenderComposition != nullptr)
    {
        if (!m_ecsRenderComposition->TryShutdown())
        {
            shutdown.render = m_ecsRenderComposition->GetStats().lastShutdownResult;
            shutdown.clean = false;
            m_lastShutdownDiagnostics = std::move(shutdown);
            RVX_CORE_WARN("Engine shutdown is awaiting ECS render proof or terminal stop");
            return;
        }
        m_lastRenderShutdownResult = m_ecsRenderComposition->GetStats().lastShutdownResult;
    }
    shutdown.render = m_lastRenderShutdownResult;

    // Every World composition has completed its owner-thread drain, including feature bridge
    // side tables and frozen feature snapshots. The Engine-global gateways can now release their
    // final Resource leases while ResourceSubsystem is still initialized.
    m_modules->Stop();
    m_waterEcsGateway.reset();
    m_particleEcsGateway.reset();

    // All World drains completed above. Release evaluator-owned immutable leases before the
    // request service cancels its remaining scene-qualified subscriptions, while Resource is
    // still fully initialized. No individual World ever shuts these Engine owners down.
    if (m_resourceAnimationEvaluator != nullptr)
    {
        m_resourceAnimationEvaluator->Shutdown();
        m_resourceAnimationEvaluator.reset();
    }
    if (m_ecsAnimationAssetService != nullptr)
    {
        m_ecsAnimationAssetService->Shutdown();
        m_ecsAnimationAssetService.reset();
    }

    // No composition can outlive the subsystems it references.
    m_ecsRenderComposition.reset();
    ShutdownSubsystems(shutdown);

    ReleaseOwnedJobSystem();
    shutdown.jobSystemStopped = !JobSystem::Get().IsInitialized();
    m_initialized = false;
    shutdown.clean = IsTerminalRenderShutdown(shutdown.render.code) &&
                     !m_subsystems.HasDeinitializationFailure() &&
                     shutdown.subsystemsStopped && shutdown.resourceSubsystemClean &&
                     shutdown.worldCountAfterShutdown == 0 && shutdown.activeWorldCleared &&
                     !m_ownsJobSystem;
    m_lastShutdownDiagnostics = std::move(shutdown);
    RVX_CORE_INFO("=== RenderVerseX Engine Shutdown Complete ===");
}

void Engine::AddModule(std::unique_ptr<IModule> module)
{
    if (!m_modules->Add(std::move(module)))
    {
        RVX_CORE_ERROR("Add modules before the engine is initialized");
    }
}

const ModuleServices& Engine::GetModuleServices() const { return m_modules->GetServices(); }

World* Engine::CreateWorld(const std::string& name)
{
    WorldConfig config;
    config.name = name;
    if (const World* existing = GetWorld(name))
    {
        config.features = existing->GetConfig().features;
    }
    return CreateWorld(config);
}

World* Engine::CreateWorld(const WorldConfig& config)
{
    if (!m_initialized)
    {
        RVX_CORE_ERROR("Cannot create World '{}' before Engine initialization", config.name);
        return nullptr;
    }
    if (m_shouldShutdown)
    {
        RVX_CORE_WARN("Cannot create World '{}' after Engine shutdown was requested", config.name);
        return nullptr;
    }
    if (config.name.empty())
    {
        RVX_CORE_ERROR("Cannot create a World with an empty name");
        return nullptr;
    }
    if (m_ecsRenderComposition == nullptr)
    {
        RVX_CORE_ERROR(
            "Cannot create World '{}' without the Engine-global ECS render composition",
            config.name);
        return nullptr;
    }
    if (config.features.animation &&
        (m_ecsAnimationAssetService == nullptr || m_resourceAnimationEvaluator == nullptr ||
         m_ecsAnimationAssetService->IsShutdown() || m_resourceAnimationEvaluator->IsShutdown()))
    {
        RVX_CORE_ERROR(
            "Cannot create World '{}' without active Engine-owned animation services",
            config.name);
        return nullptr;
    }
    if ((config.features.particles && m_particleEcsGateway == nullptr) ||
        (config.features.water && m_waterEcsGateway == nullptr))
    {
        RVX_CORE_ERROR(
            "Cannot create World '{}' without its requested ECS feature runtime gateways",
            config.name);
        return nullptr;
    }

    const auto existing = m_worlds.find(config.name);
    if (existing != m_worlds.end())
    {
        if (existing->second.destroyRequested)
        {
            RVX_CORE_WARN("World '{}' is draining and cannot be recreated yet", config.name);
            return nullptr;
        }
        if (existing->second.world->GetConfig().features != config.features)
        {
            RVX_CORE_ERROR("World '{}' already exists with different runtime features", config.name);
            return nullptr;
        }
        return existing->second.world.get();
    }

    try
    {
        // Build the complete entry before publishing it into the deterministic
        // map. No observer can acquire a World without its initialized bridge
        // composition and global ECS frame pipeline.
        WorldEntry entry;
        entry.world = std::make_unique<World>(config);

        WorldEcsRuntimeCompositionOptions options;
        options.enableAnimation = config.features.animation;
        if (options.enableAnimation)
        {
            options.animationAssetService = m_ecsAnimationAssetService;
            options.resourceAnimationEvaluator = m_resourceAnimationEvaluator;
        }
        options.particleGateway = config.features.particles ? m_particleEcsGateway.get() : nullptr;
        options.waterGateway = config.features.water ? m_waterEcsGateway.get() : nullptr;
        options.modules = m_modules.get();
        Resource::ResourceSubsystem* resources = GetSubsystem<Resource::ResourceSubsystem>();
        entry.ecsRuntime = std::make_unique<WorldEcsRuntimeComposition>(
            entry.world->GetSceneEcsRuntime(),
            m_ecsRenderComposition->GetPipeline(),
            resources,
            std::move(options));
        if (!entry.ecsRuntime->Initialize())
        {
            RVX_CORE_ERROR("Failed to initialize ECS composition for World '{}': {}", config.name,
                           entry.ecsRuntime->GetDiagnostics().lastDiagnostic);
            return nullptr;
        }

        World* result = entry.world.get();
        m_worlds.emplace(config.name, std::move(entry));
        if (m_activeWorld == nullptr)
        {
            m_activeWorld = result;
        }
        RVX_CORE_INFO("Created ECS World: {}", config.name);
        return result;
    }
    catch (const std::exception& exception)
    {
        RVX_CORE_ERROR("Failed to construct ECS World '{}': {}", config.name, exception.what());
    }
    catch (...)
    {
        RVX_CORE_ERROR("Failed to construct ECS World '{}'", config.name);
    }
    return nullptr;
}

World* Engine::GetWorld(const std::string& name) const
{
    const auto found = m_worlds.find(name);
    return found != m_worlds.end() ? found->second.world.get() : nullptr;
}

void Engine::DestroyWorld(const std::string& name)
{
    const auto found = m_worlds.find(name);
    if (found == m_worlds.end())
    {
        RVX_CORE_WARN("World '{}' not found", name);
        return;
    }
    WorldEntry& requested = found->second;
    if (requested.destroyRequested)
    {
        return;
    }

    WorldEntry* current = FindWorldEntry(m_activeWorld);
    const bool alreadyDraining = current != nullptr && current->destroyRequested;
    requested.destroyRequested = true;
    requested.resumeAfterDrain = false;
    if (alreadyDraining)
    {
        return;
    }
    if (current != nullptr && current != &requested)
    {
        current->resumeAfterDrain = true;
    }
    SelectNextWorldForShutdown();
}

IWorldEcsRuntimeServices* Engine::GetWorldEcsRuntimeServices(World* world) noexcept
{
    WorldEntry* entry = FindWorldEntry(world);
    return entry != nullptr ? entry->ecsRuntime.get() : nullptr;
}

void Engine::SetActiveWorld(World* world)
{
    if (world == nullptr)
    {
        const WorldEntry* current = FindWorldEntry(m_activeWorld);
        if (current != nullptr && current->destroyRequested)
        {
            RVX_CORE_WARN("Cannot clear the active World while its ECS removal proof is draining");
            return;
        }
        m_activeWorld = nullptr;
        return;
    }
    const WorldEntry* current = FindWorldEntry(m_activeWorld);
    if (current != nullptr && current->destroyRequested && m_activeWorld != world)
    {
        RVX_CORE_WARN("Cannot switch active Worlds while an ECS removal proof is draining");
        return;
    }
    WorldEntry* entry = FindWorldEntry(world);
    if (entry == nullptr || entry->destroyRequested)
    {
        RVX_CORE_WARN("Cannot activate a World that is not a live Engine-owned ECS World");
        return;
    }
    m_activeWorld = world;
}

void Engine::TickWorlds(float deltaTime)
{
    for (auto& [name, entry] : m_worlds)
    {
        if (entry.ecsRuntime == nullptr)
        {
            continue;
        }

        WorldEcsRuntimeCompositionTickRequest request;
        request.sceneTick.variableDeltaSeconds = deltaTime;
        request.sceneTick.variableStepSequence =
            m_effectSimulationTick == std::numeric_limits<uint64>::max() ?
                std::numeric_limits<uint64>::max() :
                m_effectSimulationTick + 1;
        request.sceneTick.fixedDeltaSeconds = m_config.fixedStepSeconds;

        if (std::isfinite(deltaTime) && deltaTime >= 0.0f && std::isfinite(m_config.fixedStepSeconds) &&
            m_config.fixedStepSeconds > 0.0f)
        {
            entry.fixedTimeAccumulatorSeconds += static_cast<float64>(deltaTime);
            const uint32 requested = ComputeRequestedFixedSteps(entry.fixedTimeAccumulatorSeconds,
                                                                static_cast<float64>(m_config.fixedStepSeconds),
                                                                m_config.maxFixedStepsPerFrame);
            request.sceneTick.fixedStepCount = requested;
        }

        const WorldEcsRuntimeCompositionTickResult result = entry.ecsRuntime->Tick(request);
        // Keep unadvanced time for a new step sequence. A post-simulation
        // failure must not cause the simulation or its input commands to run twice.
        if (result.fixedStepsConsumed != 0 && m_config.fixedStepSeconds > 0.0f)
        {
            const float64 executedSeconds =
                static_cast<float64>(result.fixedStepsConsumed) * static_cast<float64>(m_config.fixedStepSeconds);
            entry.fixedTimeAccumulatorSeconds = std::max(
                0.0,
                entry.fixedTimeAccumulatorSeconds - executedSeconds);
        }
    }
}

void Engine::ShutdownWorlds()
{
    for (auto& [name, entry] : m_worlds)
    {
        entry.destroyRequested = true;
        entry.resumeAfterDrain = false;
    }
    SelectNextWorldForShutdown();

    // Resource completion and Render proof observation are both required by
    // WorldEcsRuntimeComposition::PrepareForShutdown, so drive one full owner
    // frame while the providers are still alive on every retry.
    TickSubsystems(0.0f);
    TickWorlds(0.0f);
    RenderAfterWorlds(0.0f,
                      m_lastFrameAbsoluteTimeSeconds,
                      m_effectSimulationTick,
                      m_effectSimulationSeconds,
                      m_effectDeterministicSeed);
    FinalizeDestroyRequestedWorlds(0.0f);
}

void Engine::FinalizeDestroyRequestedWorlds(float deltaTime)
{
    (void)deltaTime;
    if (m_activeWorld == nullptr)
    {
        SelectNextWorldForShutdown();
    }
    WorldEntry* active = FindWorldEntry(m_activeWorld);
    if (active == nullptr || !active->destroyRequested || active->ecsRuntime == nullptr)
    {
        return;
    }

    WorldEcsRuntimeCompositionTickRequest request;
    request.sceneTick.fixedDeltaSeconds = m_config.fixedStepSeconds;
    if (!active->ecsRuntime->PrepareForShutdown(request))
    {
        RVX_CORE_DEBUG("ECS World shutdown drain pending: {}",
                       active->ecsRuntime->GetDiagnostics().lastDiagnostic);
        return;
    }

    const auto completed = std::find_if(
        m_worlds.begin(),
        m_worlds.end(),
        [active](const auto& item) { return &item.second == active; });
    if (completed == m_worlds.end())
    {
        return;
    }
    RVX_CORE_INFO("Destroyed ECS World: {}", completed->first);
    m_activeWorld = nullptr;
    m_worlds.erase(completed);
    SelectNextWorldForShutdown();
}

Engine::WorldEntry* Engine::FindWorldEntry(World* world) noexcept
{
    if (world == nullptr)
    {
        return nullptr;
    }
    const auto found = std::find_if(
        m_worlds.begin(),
        m_worlds.end(),
        [world](const auto& item) { return item.second.world.get() == world; });
    return found != m_worlds.end() ? &found->second : nullptr;
}

const Engine::WorldEntry* Engine::FindWorldEntry(World* world) const noexcept
{
    if (world == nullptr)
    {
        return nullptr;
    }
    const auto found = std::find_if(
        m_worlds.begin(),
        m_worlds.end(),
        [world](const auto& item) { return item.second.world.get() == world; });
    return found != m_worlds.end() ? &found->second : nullptr;
}

void Engine::SelectNextWorldForShutdown()
{
    // Finish the current publisher first. BeginShutdown cancels tracked
    // requests, so queued Worlds must wait for their turn to publish proofs.
    WorldEntry* selected = FindWorldEntry(m_activeWorld);
    if (selected == nullptr || !selected->destroyRequested)
    {
        const auto pending = std::find_if(
            m_worlds.begin(), m_worlds.end(),
            [](const auto& item) { return item.second.destroyRequested; });
        if (pending == m_worlds.end())
        {
            const auto resume = std::find_if(
                m_worlds.begin(), m_worlds.end(),
                [](const auto& item) { return item.second.resumeAfterDrain; });
            const auto live = resume != m_worlds.end() ? resume : m_worlds.begin();
            if (live != m_worlds.end())
            {
                live->second.resumeAfterDrain = false;
                m_activeWorld = live->second.world.get();
            }
            return;
        }
        selected = &pending->second;
    }

    m_activeWorld = selected->world.get();
    if (!selected->ecsRuntime->BeginShutdown())
    {
        // PrepareForShutdown retries BeginShutdown. Keep the request and the
        // publication slot until the owner can complete this exact drain.
        RVX_CORE_ERROR("World '{}' could not begin ECS shutdown drain",
                       selected->world->GetConfig().name);
    }
}

bool Engine::InitializeSubsystems()
{
    Diagnostics::TraceSpan subsystemsSpan = Diagnostics::BeginTraceSpan(
        m_config.startupTraceContext,
        "Engine.Subsystems.Initialize");
    for (const auto& subsystem : m_subsystems.GetAll())
    {
        subsystem->SetEngine(this);
    }

    auto* resources = GetSubsystem<Resource::ResourceSubsystem>();
    auto* render = GetSubsystem<RenderSubsystem>();
    auto* window = GetSubsystem<WindowSubsystem>();
    if (resources != nullptr && !m_runtimeDependencies.resourceManager.has_value())
    {
        RVX_CORE_ERROR(
            "ResourceSubsystem requires an explicit Engine runtime dependency bundle");
        subsystemsSpan.SetAttribute("result", "missing-resource-runtime-dependencies");
        return false;
    }
    if (render != nullptr)
    {
        if (resources == nullptr || window == nullptr)
        {
            RVX_CORE_ERROR(
                "ECS render composition requires ResourceSubsystem and WindowSubsystem");
            subsystemsSpan.SetAttribute("result", "missing-required-subsystem");
            return false;
        }
        if (!m_runtimeDependencies.shaderPrograms)
        {
            RVX_CORE_ERROR(
                "RenderSubsystem requires an explicit shader program provider");
            subsystemsSpan.SetAttribute("result", "missing-shader-program-provider");
            return false;
        }

        const auto windowDependency =
            m_subsystems.AddInitializationDependency<RenderSubsystem, WindowSubsystem>();
        const auto resourceDependency = m_subsystems.AddInitializationDependency<
            RenderSubsystem,
            Resource::ResourceSubsystem>();
        if (!windowDependency.IsAccepted() || !resourceDependency.IsAccepted())
        {
            RVX_CORE_ERROR("Failed to register ECS Render composition dependencies");
            subsystemsSpan.SetAttribute("result", "dependency-registration-failed");
            return false;
        }
    }

    if (resources != nullptr)
    {
        // Configure consumes its argument even on failure. A retry must never
        // treat a moved-from dependency bundle as a fresh composition.
        auto dependencies = std::exchange(m_runtimeDependencies.resourceManager, std::nullopt);
        if (!resources->Configure(m_config.resourceManager, std::move(*dependencies)))
        {
            RVX_CORE_ERROR("Failed to install Engine resource runtime dependencies");
            subsystemsSpan.SetAttribute("result", "resource-configuration-failed");
            return false;
        }
    }

    if (render != nullptr)
    {
        auto services = CreateEngineEcsRenderRuntimeCompositionServices(
            *resources,
            *render,
            *window,
            std::move(m_runtimeDependencies.shaderPrograms),
            [this]() { return m_subsystems.DeinitializeSubsystem<RenderSubsystem>(); });
        RenderRuntimeConfig renderConfig = m_config.renderRuntime;
        for (const ModuleHost::Entry& entry : m_modules->GetModules())
        {
            const std::vector<RenderFeatureFactory>& features = entry.registry.GetRenderFeatures();
            renderConfig.features.insert(renderConfig.features.end(), features.begin(), features.end());
        }
        m_ecsRenderComposition = std::make_unique<EcsRenderRuntimeComposition>(
            renderConfig, m_config.initialRenderFrameSettings, std::move(services));
        if (!m_ecsRenderComposition->PrepareBeforeSubsystemInitialization())
        {
            RVX_CORE_ERROR("Failed to prepare ECS Render composition");
            subsystemsSpan.SetAttribute("result", "render-composition-prepare-failed");
            return false;
        }
    }

    Diagnostics::TraceSpan subsystemInitializationSpan;
    const bool initialized = m_subsystems.InitializeAll(
        [this, &subsystemInitializationSpan](EngineSubsystem& subsystem)
        {
            subsystemInitializationSpan = Diagnostics::BeginTraceSpan(
                m_config.startupTraceContext,
                "EngineSubsystemInitialize",
                {{"name", subsystem.GetName()}});
            if (m_ecsRenderComposition != nullptr &&
                &subsystem == GetSubsystem<RenderSubsystem>())
            {
                m_ecsRenderComposition->BeforeRenderSubsystemInitialize();
            }
        },
        [this, resources, &subsystemInitializationSpan](EngineSubsystem& subsystem)
        {
            // A later failure may unwind Resource inside InitializeAll. Its
            // last shutdown receipt survives an early rejection on retry.
            if (&subsystem == resources)
            {
                m_resourceSubsystemStarted = true;
            }
            subsystemInitializationSpan.SetAttribute("result", "initialized");
            subsystemInitializationSpan.End();
            if (&subsystem == GetSubsystem<WindowSubsystem>())
            {
                Diagnostics::RecordTraceInstant(m_config.startupTraceContext, "WindowReady");
            }
            if (&subsystem == GetSubsystem<RenderSubsystem>())
            {
                Diagnostics::RecordTraceInstant(
                    m_config.startupTraceContext,
                    "EcsRenderRuntimeReady");
            }
        });
    subsystemsSpan.SetAttribute("result", initialized ? "initialized" : "failed");
    return initialized;
}

void Engine::TickSubsystems(float deltaTime)
{
    m_subsystems.TickAll(deltaTime);
}

void Engine::ShutdownSubsystems(EngineShutdownDiagnostics& shutdown)
{
    m_subsystems.DeinitializeAll();
    shutdown.subsystemsStopped = !m_subsystems.IsInitialized();
    if (m_resourceSubsystemStarted)
    {
        shutdown.resourceSubsystemObserved = true;
        const auto& receipt = GetSubsystem<Resource::ResourceSubsystem>()->GetLastShutdownDiagnostics();
        shutdown.resourceSubsystemClean = receipt.available && receipt.clean;
    }
}

void Engine::ReleaseOwnedJobSystem()
{
    if (m_ownsJobSystem)
    {
        JobSystem::Get().Shutdown();
        m_ownsJobSystem = false;
    }
}

bool Engine::RollbackFailedInitialization()
{
    m_shouldShutdown = true;
    m_initializationRollbackPending = true;
    EngineShutdownDiagnostics shutdown;
    shutdown.available = true;
    shutdown.initializationAttempted = true;
    shutdown.frameNumber = m_frameNumber;
    shutdown.subsystemCount = m_subsystems.GetCount();

    // Render may need another owner-thread attempt. Keep the pool and all
    // remaining services alive until its terminal drain has completed.
    const bool drained = DrainFailedInitialization(shutdown);
    if (drained)
    {
        ReleaseOwnedJobSystem();
        m_initializationRollbackPending = false;
    }
    shutdown.render = m_lastRenderShutdownResult;
    shutdown.worldCountAfterShutdown = m_worlds.size();
    shutdown.activeWorldCleared = m_activeWorld == nullptr;
    shutdown.jobSystemStopped = !JobSystem::Get().IsInitialized();
    shutdown.clean = drained && shutdown.subsystemsStopped && shutdown.resourceSubsystemClean &&
                     shutdown.activeWorldCleared &&
                     !m_subsystems.HasDeinitializationFailure() &&
                     shutdown.worldCountAfterShutdown == 0 && !m_ownsJobSystem;
    m_lastShutdownDiagnostics = std::move(shutdown);
    return drained;
}

bool Engine::DrainFailedInitialization(EngineShutdownDiagnostics& shutdown)
{
    // InitializeAll may already have unwound a failed subsystem sequence, but
    // the configured ECS render owner still holds the only proof/lifecycle
    // contract for that sequence. Never reset it directly: first request its
    // ordered Resource -> Render terminal drain while the subsystem objects
    // (and their service seams) are still retained by this Engine.
    if (m_ecsRenderComposition != nullptr &&
        m_ecsRenderComposition->GetStats().renderConfigured)
    {
        if (!m_ecsRenderComposition->TryShutdown())
        {
            m_lastRenderShutdownResult =
                m_ecsRenderComposition->GetStats().lastShutdownResult;
            RVX_CORE_ERROR(
                "Engine initialization rollback is awaiting ECS render terminal shutdown");
            return false;
        }
        m_lastRenderShutdownResult =
            m_ecsRenderComposition->GetStats().lastShutdownResult;
    }

    if (m_ecsRenderComposition != nullptr &&
        m_ecsRenderComposition->GetStats().renderConfigured &&
        !m_ecsRenderComposition->GetStats().shutdownComplete)
    {
        return false;
    }

    // This path runs before ResourceSubsystem deinitialization. It is safe to discard only an
    // un-published or failed-initialization animation owner here; a successful runtime takes the
    // normal World-drain path in Shutdown().
    if (m_resourceAnimationEvaluator != nullptr)
    {
        m_resourceAnimationEvaluator->Shutdown();
        m_resourceAnimationEvaluator.reset();
    }
    if (m_ecsAnimationAssetService != nullptr)
    {
        m_ecsAnimationAssetService->Shutdown();
        m_ecsAnimationAssetService.reset();
    }

    // Failed initialization never publishes a World, so no bridge consumer can retain these
    // owners. Release them before ResourceSubsystem is deinitialized.
    m_modules->Stop();
    m_waterEcsGateway.reset();
    m_particleEcsGateway.reset();

    // An unconfigured prepared owner has no Render state or proof to drain.
    m_ecsRenderComposition.reset();
    m_activeWorld = nullptr;
    m_worlds.clear();
    ShutdownSubsystems(shutdown);
    return true;
}

void Engine::RenderAfterWorlds(float32 deltaTime,
                               float64 absoluteTimeSeconds,
                               uint64 simulationTick,
                               float64 simulationSeconds,
                               uint32 deterministicSeed,
                               IFramePublicationGate* gate)
{
    if (m_ecsRenderComposition == nullptr)
    {
        return;
    }

    const WorldEntry* active = FindWorldEntry(m_activeWorld);
    if (active == nullptr || active->ecsRuntime == nullptr ||
        (active->destroyRequested &&
         !active->ecsRuntime->NeedsRenderPublicationDuringShutdown()))
    {
        // Final camera retirement deliberately produces a camera-less Scene
        // cleanup tick. Never publish that snapshot; still observe completed
        // progress so a previously published removal can release its proof.
        static_cast<void>(m_ecsRenderComposition->PollCompletedProgress());
        return;
    }

    const std::shared_ptr<const SceneECS::FrozenSceneSnapshot> snapshot =
        active->world->GetSceneEcsRuntime().GetLatestFrozenSnapshot();
    static_cast<void>(m_ecsRenderComposition->Tick(
        snapshot.get(),
        deltaTime,
        absoluteTimeSeconds,
        simulationTick,
        simulationSeconds,
        deterministicSeed,
        gate));
}

bool Engine::SetRenderFrameSettings(const RenderFrameSettings& settings) noexcept
{
    if (m_ecsRenderComposition != nullptr)
    {
        return m_ecsRenderComposition->SetFrameSettings(settings);
    }
    if (!IsValidRenderFrameSettings(settings))
    {
        return false;
    }
    m_config.initialRenderFrameSettings = settings;
    return true;
}

const RenderFrameSettings& Engine::GetRenderFrameSettings() const noexcept
{
    return m_ecsRenderComposition != nullptr ? m_ecsRenderComposition->GetFrameSettings() :
                                               m_config.initialRenderFrameSettings;
}

uint64 Engine::RequestRenderTemporalReset() noexcept
{
    return m_ecsRenderComposition != nullptr ? m_ecsRenderComposition->RequestTemporalReset() : 0;
}

bool Engine::ResetEffectFrameTime(uint32 deterministicSeed) noexcept
{
    if (deterministicSeed == 0)
    {
        return false;
    }
    m_effectSimulationTick = 0;
    m_effectSimulationSeconds = 0.0;
    m_effectDeterministicSeed = deterministicSeed;
    return true;
}

bool Engine::RequestRenderFrameCapture(const RenderFrameCaptureRequest& request) noexcept
{
    return m_ecsRenderComposition != nullptr && m_ecsRenderComposition->QueueCapture(request);
}

bool Engine::RequestRenderSurfaceResize(uint32 width, uint32 height)
{
    return m_ecsRenderComposition != nullptr &&
           m_ecsRenderComposition->RequestSurfaceResize(width, height);
}

EngineRenderRuntimeDiagnostics Engine::GetRenderRuntimeDiagnostics() const noexcept
{
    EngineRenderRuntimeDiagnostics diagnostics;
    if (!m_initialized || m_ecsRenderComposition == nullptr)
    {
        return diagnostics;
    }

    const EcsRenderRuntimeCompositionStats& stats = m_ecsRenderComposition->GetStats();
    diagnostics.available = stats.renderConfigured && !stats.shutdownComplete;
    diagnostics.temporalEpoch = stats.temporalEpoch;
    diagnostics.temporalResetCount = stats.temporalResetCount;
    if (stats.lastAcceptedFrame.has_value())
    {
        const EcsRenderAcceptedFrameEvidence& accepted = *stats.lastAcceptedFrame;
        diagnostics.requiredSceneFrameSequence = accepted.carryingFrameSequence;
        diagnostics.requiredSceneRevision = accepted.targetRenderSceneRevision;
        diagnostics.cameraIdentity = accepted.selectedCamera.GetPackedValue();
        diagnostics.cameraCutRevision = accepted.selectedCameraCutRevision;
        diagnostics.acceptedExtractionDiagnostics.acceptedPublicationCount = stats.publicationAccepted;
        diagnostics.acceptedExtractionDiagnostics.lastAcceptedSourceFrameSequence =
            accepted.carryingFrameSequence;
        diagnostics.acceptedExtractionDiagnostics.lastAcceptedSceneRevision =
            accepted.targetRenderSceneRevision;
    }
    return diagnostics;
}
} // namespace RVX
