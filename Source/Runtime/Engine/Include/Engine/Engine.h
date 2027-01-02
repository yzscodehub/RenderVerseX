#pragma once

/**
 * @file Engine.h
 * @brief Main engine class - coordinates all subsystems
 */

#include "Core/Event/EventBus.h"
#include "Core/Diagnostics/Trace.h"
#include "Core/Subsystem/EngineSubsystem.h"
#include "Core/Subsystem/SubsystemCollection.h"
#include "Engine/ECS/IWorldEcsRuntimeServices.h"
#include "Engine/EngineRuntimeDependencies.h"
#include "Engine/FramePublicationGate.h"
#include "Engine/RenderRuntimeDiagnostics.h"
#include "Render/RenderRuntimeTypes.h"
#include "RenderContracts/RenderFrameTypes.h"
#include "Resource/ResourceManager.h"

#include <functional>
#include <map>
#include <memory>
#include <string>

namespace RVX
{
    // Forward declarations
    class EcsRenderRuntimeComposition;
    class IModule;
    class ModuleHost;
    class ModuleServices;
    class WorldEcsRuntimeComposition;
    class World;
    struct WorldConfig;
    namespace Particle
    {
        class ParticleEcsRuntimeGateway;
    }
    namespace Water
    {
        class WaterEcsRuntimeGateway;
    }
    /**
     * @brief Engine configuration
     */
    struct EngineConfig
    {
        const char* appName = "RenderVerseX";
        uint32_t windowWidth = 1280;
        uint32_t windowHeight = 720;
        bool enableJobSystem = true;
        size_t jobWorkerCount = 0;  // 0 = auto (hardware concurrency)
        /** @brief Optional correlated diagnostics context; disabled by default. */
        Diagnostics::TraceContext startupTraceContext{};
        RenderRuntimeConfig renderRuntime{};
        RenderFrameSettings initialRenderFrameSettings{};
        /** @brief Non-zero deterministic base seed frozen into effect frames. */
        uint32 effectDeterministicSeed = 1;
        /** @brief Length of one fixed step. All modules and all Worlds share it. */
        float32 fixedStepSeconds = 1.0f / 60.0f;
        /** @brief Fixed steps in one frame. The rest of the time waits for the next frame. */
        uint32 maxFixedStepsPerFrame = 4;
        Resource::ResourceManagerConfig resourceManager{};
    };

    /** @brief Immutable evidence captured across the most recent shutdown. */
    struct EngineShutdownDiagnostics
    {
        bool available = false;
        bool initializationAttempted = false;
        bool initializationSucceeded = false;
        uint64 frameNumber = 0;
        size_t worldCountBeforeShutdown = 0;
        size_t worldCountAfterShutdown = 0;
        size_t subsystemCount = 0;
        bool subsystemsStopped = false;
        bool resourceSubsystemObserved = false;
        bool resourceSubsystemClean = true;
        bool activeWorldCleared = false;
        // Observed global state. A host-owned pool may remain live after clean shutdown.
        bool jobSystemStopped = false;
        RenderShutdownResult render{};
        bool clean = false;
    };

    /**
     * @brief Main engine class
     *
     * The Engine coordinates all subsystems and provides the main game loop.
     * Uses the EngineSubsystem pattern for modular, dependency-aware initialization.
     *
     * Built-in subsystems (from Runtime module):
     * - WindowSubsystem: Window creation and management
     * - InputSubsystem: Input polling and events
     * - TimeSubsystem: Frame timing
     *
     * Render subsystems (from Render module):
     * - RenderSubsystem: Rendering coordination
     *
     * Usage:
     * @code
     * // Supply the host's resource and shader dependencies.
     * Engine engine(std::move(dependencies));
     * engine.SetConfig(config);
     *
     * // Add subsystems (order doesn't matter - dependencies are resolved automatically)
     * engine.AddSubsystem<WindowSubsystem>();
     * engine.AddSubsystem<InputSubsystem>();
     * engine.AddSubsystem<Resource::ResourceSubsystem>();
     * engine.AddSubsystem<RenderSubsystem>();
     *
     * if (engine.Initialize()) {
     *     while (!engine.ShouldShutdown()) {
     *         engine.Tick();
     *     }
     *     // Keep the host's services alive through the entire drain.
     *     const auto deadline = std::chrono::steady_clock::now() + config.renderRuntime.shutdownWatchdog;
     *     do {
     *         engine.Shutdown();
     *         if (!engine.IsInitialized()) break;
     *         std::this_thread::sleep_for(std::chrono::milliseconds(1));
     *     } while (std::chrono::steady_clock::now() < deadline);
     *     // Check GetLastShutdownDiagnostics().clean before reporting success.
     * }
     * @endcode
     */
    class Engine
    {
    public:
        explicit Engine(EngineRuntimeDependencies dependencies);
        ~Engine();

        // Non-copyable
        Engine(const Engine&) = delete;
        Engine& operator=(const Engine&) = delete;

        /// Get the global engine instance (if using singleton pattern)
        static Engine* Get();

        // =====================================================================
        // Configuration
        // =====================================================================

        /// Set engine configuration (call before Initialize)
        void SetConfig(const EngineConfig& config) { m_config = config; }
        const EngineConfig& GetConfig() const { return m_config; }

        // =====================================================================
        // Subsystem Management
        // =====================================================================

        /**
         * @brief Add a subsystem
         * @tparam T Subsystem type (must derive from EngineSubsystem)
         * @return Pointer to the added subsystem
         */
        template<typename T, typename... Args>
        T* AddSubsystem(Args&&... args)
        {
            auto* subsystem = m_subsystems.AddSubsystem<T>(std::forward<Args>(args)...);
            subsystem->SetEngine(this);
            return subsystem;
        }

        /**
         * @brief Get a subsystem by type
         * @return Pointer to subsystem or nullptr if not found
         */
        template<typename T>
        T* GetSubsystem() const
        {
            return m_subsystems.GetSubsystem<T>();
        }

        /**
         * @brief Check if a subsystem exists
         */
        template<typename T>
        bool HasSubsystem() const
        {
            return m_subsystems.HasSubsystem<T>();
        }

        // =====================================================================
        // Modules
        // =====================================================================

        /**
         * @brief Add an optional module. Call it before Initialize.
         *
         * Initialize fails if a module that it needs is missing. The order of the calls
         * does not matter, the modules start in the order of their dependencies.
         */
        void AddModule(std::unique_ptr<IModule> module);
        /** @brief Services of the modules, available between Initialize and Shutdown. */
        [[nodiscard]] const ModuleServices& GetModuleServices() const;

        // =====================================================================
        // World Management
        // =====================================================================

        /**
         * @brief Reuse a live World by name or create one with the default features.
         * @param name Name of the world (default: "Main")
         * @return Pointer to the created world
         */
        World* CreateWorld(const std::string& name = "Main");

        /**
         * @brief Create a World from a complete pre-initialization contract.
         * An existing World must match the requested features to be reused.
         * @param config World configuration applied before subsystems initialize.
         * @return A live World, or nullptr on initialization failure or feature conflict.
         */
        World* CreateWorld(const WorldConfig& config);

        /**
         * @brief Get a world by name
         * @param name Name of the world
         * @return Pointer to the world or nullptr if not found
         */
        World* GetWorld(const std::string& name = "Main") const;

        /**
         * @brief Request asynchronous destruction. One World at a time owns
         * removal publication. Remaining requests drain in name order before
         * the original active World resumes, if it still exists.
         * @param name Name of the world to destroy
         */
        void DestroyWorld(const std::string& name);

        /** @brief Return the Engine-owned ECS request and diagnostics service for a World. */
        [[nodiscard]] IWorldEcsRuntimeServices*
        GetWorldEcsRuntimeServices(World* world) noexcept;

        /**
         * @brief Set the active world for rendering
         * @param world The world to set as active (must be owned by this engine)
         */
        void SetActiveWorld(World* world);

        /**
         * @brief Get the currently active world
         * @return Pointer to the active world or nullptr
         */
        World* GetActiveWorld() const { return m_activeWorld; }

        // =====================================================================
        // Lifecycle
        // =====================================================================

        /// Initialize the engine and all subsystems. Retry on this instance
        /// requires that all required move-only runtime dependencies remain
        /// available. Once consumed, construct a new Engine with a fresh bundle.
        bool Initialize();

        /// Process one frame (uses internal time tracking)
        void Tick();

        /// Process one frame with explicit delta time
        void Tick(float deltaTime);

        /**
         * @brief Process one frame with an explicit deterministic effect clock.
         *
         * Both values must be finite and non-negative. Invalid input is rejected
         * without advancing frame, simulation, render, or clock state.
         */
        void TickFixed(float32 deltaTime, float64 absoluteTimeSeconds);

        /** Borrow the gate only during this tick. No callback occurs without a ready candidate. */
        void TickFixed(float32 deltaTime, float64 absoluteTimeSeconds, IFramePublicationGate& gate);

        /**
         * @brief Advance the normal Engine frame path using internal time tracking.
         *
         * With a render runtime available, this path drives Engine-owned Scene
         * snapshot publication and presentation proof, including asynchronous
         * World removal. Without a render runtime, it advances the Engine frame
         * without publishing a Scene snapshot to Render. Call this method on its
         * own, without separate RenderSubsystem calls.
         */
        void TickWithoutRender();

        /**
         * @brief Advance the same Engine frame path with an explicit delta time.
         * @see TickWithoutRender()
         */
        void TickWithoutRender(float deltaTime);

        /// Advance shutdown once on the owner thread. Retry while initialized.
        /// Retain host dependencies until the Engine leaves scope. Destruction
        /// retries unfinished drains within the render shutdown watchdog and
        /// fails closed if the required terminal proofs remain unavailable.
        void Shutdown();

        /// Request engine shutdown (sets shutdown flag)
        void RequestShutdown() { m_shouldShutdown = true; }

        /// Check if shutdown was requested
        bool ShouldShutdown() const { return m_shouldShutdown; }

        /// Check if engine is initialized
        bool IsInitialized() const { return m_initialized; }

        // =====================================================================
        // Update-Owned Render Controls
        // =====================================================================

        /** @brief Replace settings copied into subsequently extracted frames. */
        [[nodiscard]] bool SetRenderFrameSettings(
            const RenderFrameSettings& settings) noexcept;
        [[nodiscard]] const RenderFrameSettings&
            GetRenderFrameSettings() const noexcept;
        /** @brief Advance the temporal epoch and reset the next accepted frame. */
        [[nodiscard]] uint64 RequestRenderTemporalReset() noexcept;
        /**
         * @brief Reset the update-owned effect tick before a deterministic epoch.
         *
         * This never reads a wall clock. Callers that also invalidate temporal
         * resources must explicitly request a render temporal reset.
         */
        [[nodiscard]] bool ResetEffectFrameTime(uint32 deterministicSeed) noexcept;
        /** @brief Queue one owned capture request for the next accepted frame. */
        [[nodiscard]] bool RequestRenderFrameCapture(
            const RenderFrameCaptureRequest& request) noexcept;
        /** @brief Queue an explicit render-surface extent generation. */
        [[nodiscard]] bool RequestRenderSurfaceResize(uint32 width,
                                                      uint32 height);
        /**
         * @brief Return a copy of the live update-owned render observation.
         *
         * A failed initialization or a shutdown returns an unavailable value.
         */
        [[nodiscard]] EngineRenderRuntimeDiagnostics
            GetRenderRuntimeDiagnostics() const noexcept;
        [[nodiscard]] const RenderShutdownResult&
            GetLastRenderShutdownResult() const noexcept
        {
            return m_lastRenderShutdownResult;
        }
        [[nodiscard]] const EngineShutdownDiagnostics&
            GetLastShutdownDiagnostics() const noexcept
        {
            return m_lastShutdownDiagnostics;
        }
        // =====================================================================
        // Accessors
        // =====================================================================

        /// Get the event bus
        EventBus& GetEventBus() { return EventBus::Get(); }

        /// Get current frame number
        uint64_t GetFrameNumber() const { return m_frameNumber; }

    private:
        struct WorldEntry;

        bool InitializeSubsystems();
        void TickFrame(float32 deltaTime, float64 absoluteTimeSeconds,
                       IFramePublicationGate* gate = nullptr);
        void TickSubsystems(float deltaTime);
        void ShutdownSubsystems(EngineShutdownDiagnostics& shutdown);
        void TickWorlds(float deltaTime);
        void ShutdownWorlds();
        void RenderAfterWorlds(float32 deltaTime,
                               float64 absoluteTimeSeconds,
                               uint64 simulationTick,
                               float64 simulationSeconds,
                               uint32 deterministicSeed,
                               IFramePublicationGate* gate = nullptr);
        void FinalizeDestroyRequestedWorlds(float deltaTime);
        void ReleaseOwnedJobSystem();
        [[nodiscard]] bool RollbackFailedInitialization();
        [[nodiscard]] bool DrainFailedInitialization(EngineShutdownDiagnostics& shutdown);
        [[nodiscard]] WorldEntry* FindWorldEntry(World* world) noexcept;
        [[nodiscard]] const WorldEntry* FindWorldEntry(World* world) const noexcept;
        void SelectNextWorldForShutdown();

        struct WorldEntry
        {
            std::unique_ptr<World> world;
            std::unique_ptr<WorldEcsRuntimeComposition> ecsRuntime;
            float64 fixedTimeAccumulatorSeconds = 0.0;
            // Mark the original entry itself so removal, including same-name
            // recreation during a drain, cannot leave a stale resume target.
            bool resumeAfterDrain = false;
            bool destroyRequested = false;
        };

        EngineConfig m_config;
        EngineRuntimeDependencies m_runtimeDependencies;
        SubsystemCollection<EngineSubsystem> m_subsystems;

        // World management
        // Declared before World entries so entries drain and destruct while the
        // global proof owner and its Render/Resource references remain alive.
        std::unique_ptr<EcsRenderRuntimeComposition> m_ecsRenderComposition;
        // These Engine-wide animation owners outlive every World composition.
        // Declaration order is deliberate: Worlds destruct first, then the evaluator releases
        // its immutable leases, then the request service releases Resource subscriptions.
        std::shared_ptr<AnimationSceneAdapters::EcsAnimationAssetService>
            m_ecsAnimationAssetService;
        std::shared_ptr<AnimationSceneAdapters::ResourceAnimationEcsEvaluator>
            m_resourceAnimationEvaluator;
        // These Engine-global feature gateway owners deliberately precede World entries. Every
        // World owns only a bridge consumer, so World destruction and its exact drain proof run
        // before the resource-owning Particle gateway or value-only Water gateway resets.
        std::unique_ptr<Particle::ParticleEcsRuntimeGateway> m_particleEcsGateway;
        std::unique_ptr<Water::WaterEcsRuntimeGateway> m_waterEcsGateway;
        // Worlds hold parts of the modules, so the modules go after them.
        std::unique_ptr<ModuleHost> m_modules;
        std::map<std::string, WorldEntry> m_worlds;
        World* m_activeWorld = nullptr;
        RenderShutdownResult m_lastRenderShutdownResult{};
        EngineShutdownDiagnostics m_lastShutdownDiagnostics{};

        bool m_initialized = false;
        bool m_ownsJobSystem = false;
        bool m_resourceSubsystemStarted = false;
        bool m_initializationRollbackPending = false;
        bool m_shouldShutdown = false;
        uint64_t m_frameNumber = 0;
        /** Deterministic accumulator used only by the compatibility Tick(delta) API. */
        float64 m_compatibilityElapsedTimeSeconds = 0.0;
        /** Last valid effect time supplied to a completed Engine frame. */
        float64 m_lastFrameAbsoluteTimeSeconds = 0.0;
        /** Update-owned tick frozen into EffectFrameTime; zero is a valid first tick. */
        uint64 m_effectSimulationTick = 0;
        /** Effect epoch time accumulated from supplied simulation steps, never wall time. */
        float64 m_effectSimulationSeconds = 0.0;
        uint32 m_effectDeterministicSeed = 1;

        static Engine* s_instance;
    };
} // namespace RVX
