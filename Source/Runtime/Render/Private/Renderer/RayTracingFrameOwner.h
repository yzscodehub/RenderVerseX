#pragma once

#include "Render/RayTracing/RayTracingSceneManager.h"
#include "Render/Renderer/SceneRendererTypes.h"

#include <memory>
#include <span>

namespace RVX
{
    class HybridRayTracingFramePlan;
    class RenderGraph;
    class RenderResourceRegistry;
    class RenderRetirementQueue;
    class RenderScene;
    class RenderSubmissionTracker;
    struct RayTracingSceneRecordInput;
    struct RayTracedReflectionDenoisePassConfig;
    struct RayTracedReflectionPassConfig;
    struct RayTracedReflectionPassStats;
    struct RayTracedShadowPassStats;
    struct ShadowPassConfig;

    /** Owns a prepared ray-tracing scene and its exact graph recording token. */
    class RayTracingFrameOwner final
    {
    public:
        void ApplyBudgetSettings(const SceneRayTracingBudgetSettings& settings);
        void ApplyBudget(
            uint32 width, uint32 height,
            const RayTracedShadowPassStats& previousShadowStats,
            const RayTracedReflectionPassStats& previousReflectionStats,
            ShadowPassConfig& shadowConfig, RayTracedReflectionPassConfig& reflectionConfig,
            RayTracedReflectionDenoisePassConfig& denoiseConfig,
            bool shadowRequested, bool reflectionRequested, bool denoiseRequested);
        [[nodiscard]] const SceneRayTracingBudgetSettings& GetBudgetSettings() const noexcept
        {
            return m_rayTracingBudgetSettings;
        }
        [[nodiscard]] const SceneRayTracingFrameStats& GetBudgetStats() const noexcept
        {
            return m_rayTracingFrameBudgetStats;
        }

        void Initialize(IRHIDevice* device);
        void Shutdown();

        void Prepare(const RenderScene& scene, const RenderResourceRegistry* resources,
                     RenderSubmissionTracker* tracker, std::span<const uint32> candidates,
                     bool requested, bool diffuseGIEnabled);
        [[nodiscard]] RayTracingSceneRecordInput AddBuildPass(RenderGraph* graph, bool required);

        [[nodiscard]] bool HasMissingRecordingToken() const noexcept;
        [[nodiscard]] bool NotifySubmission(
            const GPUCompletionToken& completion, RenderSubmissionTracker& tracker,
            const HybridRayTracingFramePlan* hybridPlan, bool& submissionAccepted);
        void ReleaseUnsubmitted();
        void RetireOwnerSnapshots(const GPUCompletionToken& completion,
                                  RenderRetirementQueue& retirement);

        [[nodiscard]] RayTracingSceneManager* GetManager() const noexcept
        {
            return m_rayTracingSceneManager.get();
        }

        [[nodiscard]] const RayTracingSceneManagerStats& GetStats() const noexcept
        {
            return m_rayTracingSceneStats;
        }

    private:
        SceneRayTracingBudgetSettings m_rayTracingBudgetSettings;
        SceneRayTracingFrameStats m_rayTracingFrameBudgetStats;
        float m_rayTracingGpuBudgetQualityScale = 1.0f;
        float m_rayTracingShadowGpuBudgetQualityScale = 1.0f;
        float m_rayTracingReflectionGpuBudgetQualityScale = 1.0f;
        float m_rayTracingLastMeasuredGpuMs = 0.0f;
        float m_rayTracingLastShadowMeasuredGpuMs = 0.0f;
        float m_rayTracingLastReflectionMeasuredGpuMs = 0.0f;
        bool m_rayTracingLastMeasuredGpuMsValid = false;
        bool m_rayTracingLastShadowMeasuredGpuMsValid = false;
        bool m_rayTracingLastReflectionMeasuredGpuMsValid = false;
        uint64 m_rayTracingGpuBudgetLastShadowEndTimestamp = 0;
        uint64 m_rayTracingGpuBudgetLastReflectionEndTimestamp = 0;
        uint32 m_rayTracingGpuBudgetOverBudgetFrameCount = 0;
        uint32 m_rayTracingGpuBudgetUnderBudgetFrameCount = 0;
        uint32 m_rayTracingShadowGpuBudgetOverBudgetFrameCount = 0;
        uint32 m_rayTracingShadowGpuBudgetUnderBudgetFrameCount = 0;
        uint32 m_rayTracingReflectionGpuBudgetOverBudgetFrameCount = 0;
        uint32 m_rayTracingReflectionGpuBudgetUnderBudgetFrameCount = 0;
        std::unique_ptr<RayTracingSceneManager> m_rayTracingSceneManager;
        RayTracingSceneManagerStats m_rayTracingSceneStats{};
        RayTracingSceneRecordingToken m_rayTracingSceneRecordingToken{};
    };
} // namespace RVX
