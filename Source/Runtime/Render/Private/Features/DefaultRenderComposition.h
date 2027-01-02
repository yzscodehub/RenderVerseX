#pragma once

#include "Features/DefaultRenderPassBundle.h"
#include "Render/Features/RenderFeatureRegistry.h"
#include "Render/Features/RenderFeatureServices.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/PostProcess/PostProcessStack.h"
#include "Render/PostProcess/SSR.h"
#include "Render/RayTracing/HybridRayTracingFramePlan.h"
#include "Render/Reflection/ReflectionFramePlan.h"

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace RVX
{
    class IRHIDevice;
    class PipelineCache;
    class PostProcessStack;
    class ResourceViewCache;
    class OpaqueSceneColorHistory;
    class CoatReflections;
    class DiffuseGI;
    class DiffuseGIHistory;
    class RayTracingSceneManager;
    class RenderResourceRegistry;
    class RenderSubmissionTracker;

    /** Frozen inputs owned by one composition recording, independent of adapters. */
    struct RenderCompositionReflectionInputs
    {
        std::shared_ptr<const ReflectionFramePlan> plan{};
        std::array<RGTextureHandle, RVX_SSR_LOCAL_PROBE_CAPACITY> probeTextures{};
        std::array<bool, RVX_SSR_LOCAL_PROBE_CAPACITY> probeReady{};
        std::optional<SSRConfig> ssrQualityPolicy{};
        uint64 ssrConfigurationIdentity = 0;
        uint64 ssrPipelineIdentity = 0;
        std::optional<HybridRayTracingFramePlan> hybridRayTracingPlan{};
    };

    struct RenderCompositionVolumetricInputs
    {
        RenderVolumetricLightingSettings settings{};
        RenderViewHistoryIdentity historyCandidate{};
        RenderViewHistoryIdentity historySource{};
        RenderHistoryResetReason historyResetReasons =
            RenderHistoryResetReason::HistoryUnavailable;
        bool historyAvailable = false;
    };

    struct RenderCompositionAmbientOcclusionInputs
    {
        RenderAmbientOcclusionSettings settings{};
        RenderViewHistoryIdentity historyIdentity{};
        RenderHistoryResetReason historyResetReasons =
            RenderHistoryResetReason::HistoryUnavailable;
        bool historyAvailable = false;
    };

    struct RenderCompositionPostProcessInputs
    {
        RenderFrameIdentity frameIdentity{};
        RenderViewIdentity viewIdentity{};
        RGTextureHandle presentableColor{};
        SceneTextures::Metadata presentableColorMetadata{};
        PostProcessFrameInputs frameInputs{};
    };

    struct RenderCompositionFrameInputs
    {
        RenderPassRecordContext pass{};
        RenderCompositionReflectionInputs reflection{};
        RenderCompositionVolumetricInputs volumetricLighting{};
        RenderCompositionAmbientOcclusionInputs ambientOcclusion{};
        RenderCompositionPostProcessInputs postProcess{};
    };

    /** Value-only accounting; recipe-specific aggregation stays with its owner. */
    struct RenderCompositionPassChainSnapshot
    {
        uint64 frameSequence = 0;
        size_t registeredPassCount = 0;
        size_t graphPassCount = 0;
        size_t skippedDisabledPassCount = 0;
        size_t skippedUnsupportedPassCount = 0;
        std::vector<RenderPassStatus> passStatuses{};
        std::vector<std::string> graphPassNames{};
        std::vector<std::string> unsupportedPassNames{};
    };

    struct RenderHistoryParticipants
    {
        bool postProcess = false;
        bool ambientOcclusion = false;
        bool volumetricLighting = false;
        bool rayTracedReflection = false;
        bool diffuseGI = false;
        bool coat = false;

        [[nodiscard]] bool MatchesIndirectWork(const RenderExecutionReceipt& receipt) const noexcept;

        [[nodiscard]] bool Any() const noexcept
        {
            return postProcess || ambientOcclusion ||
                   volumetricLighting || rayTracedReflection || diffuseGI || coat;
        }
    };

    /**
     * @brief Private owner for the default renderer's passes and features.
     *
     * SceneRenderer owns exactly one composition and delegates feature lifecycle
     * operations through value contracts. The registry-owned feature objects and bundle-owned
     * pass objects therefore share one atomic lifetime boundary.
     */
    class DefaultRenderComposition final
    {
    public:
        DefaultRenderComposition();
        ~DefaultRenderComposition();

        DefaultRenderComposition(const DefaultRenderComposition&) = delete;
        DefaultRenderComposition& operator=(const DefaultRenderComposition&) = delete;

        [[nodiscard]] DefaultRenderPassBundle& GetPassBundle() noexcept;
        [[nodiscard]] const DefaultRenderPassBundle&
            GetPassBundle() const noexcept;
        /** Install the built-in set while preserving pre-initialize AddPass work. */
        void InstallDefaultPassBundle(
            std::unique_ptr<DefaultRenderPassBundle> passBundle);
        [[nodiscard]] bool HasInstalledDefaultPassBundle() const noexcept
        {
            return m_defaultPassBundleInstalled;
        }

        template <typename T>
        [[nodiscard]] T* FindPass() noexcept
        {
            return m_passBundle != nullptr
                ? m_passBundle->FindPass<T>()
                : nullptr;
        }

        template <typename T>
        [[nodiscard]] const T* FindPass() const noexcept
        {
            return m_passBundle != nullptr
                ? m_passBundle->FindPass<T>()
                : nullptr;
        }

        void BeginFeatureRegistration();
        [[nodiscard]] RenderFeatureRegistryCode DeclareImplementedRecipe(
            RenderPipelineRecipe recipe);
        [[nodiscard]] RenderFeatureRegistryCode RegisterFeature(
            std::unique_ptr<IRenderFeature> feature);
        [[nodiscard]] RenderFeatureRegistryCode SealFeatures();
        void ResetFeatures() noexcept;
        [[nodiscard]] RenderFeatureRegistry* GetFeatureRegistry() noexcept;
        [[nodiscard]] const RenderFeatureRegistry*
            GetFeatureRegistry() const noexcept;
        [[nodiscard]] size_t GetFeatureCount() const noexcept;

        /** Install the built-in ownership boundary without reconstructing passes. */
        [[nodiscard]] bool InitializeDefaultFeatures(
            const DefaultRenderPassBundleDependencies& dependencies);
        [[nodiscard]] bool EnsureDefaultFeatures(PipelineCache* pipelineCache);
        [[nodiscard]] bool HasRecipeComposition(RenderPipelineRecipe recipe) const noexcept;
        [[nodiscard]] bool HasFeatureRegistry() const noexcept;
        void SetFrameRecordInputs(RenderCompositionFrameInputs inputs);
        [[nodiscard]] RenderFeatureFramePrepareResult PrepareFrame(RenderFeatureContext context);
        [[nodiscard]] RenderFeatureRegistryCode AddPasses(
            RenderFeatureGraphBuilder& builder, RenderGraphBlackboard& blackboard);
        [[nodiscard]] RenderFeatureRegistryCode FinalizeGraphExecution(const RenderGraph& graph);
        [[nodiscard]] RenderExecutionReceipt CollectExecutionReceipt(
            const RenderExecutionBuildIdentity& identity = {}) const;
        [[nodiscard]] RenderCompositionPassChainSnapshot CollectPassChainSnapshot(
            RenderPipelineRecipe recipe) const;
        [[nodiscard]] std::string GetCompositionFailureDiagnostic(
            RenderPipelineRecipe recipe, RenderFeatureRegistryCode code) const;

        [[nodiscard]] bool HasAmbientOcclusion() const noexcept;
        [[nodiscard]] bool HasVolumetricLighting() const noexcept;
        [[nodiscard]] bool HasPostProcessPipeline() const noexcept;
        [[nodiscard]] bool HasReflection() const noexcept;
        void AmbientOcclusionAbandonHistoryCandidate() noexcept;
        void AmbientOcclusionResetHistory() noexcept;
        void AmbientOcclusionShutdown() noexcept;
        [[nodiscard]] bool AmbientOcclusionRequiresHistoryCommit() const noexcept;
        [[nodiscard]] bool AmbientOcclusionNotifyHistorySubmission(
            const RenderViewHistoryIdentity& identity) noexcept;
        [[nodiscard]] bool AmbientOcclusionCanCommitHistoryAfterPresent(
            const RenderViewHistoryIdentity& identity) const noexcept;
        [[nodiscard]] bool AmbientOcclusionCommitHistoryAfterPresent(
            const RenderViewHistoryIdentity& identity) noexcept;
        void VolumetricLightingAbandonHistoryCandidate() noexcept;
        void VolumetricLightingResetHistory() noexcept;
        void VolumetricLightingShutdown() noexcept;
        [[nodiscard]] bool VolumetricLightingRequiresHistoryCommit() const noexcept;
        [[nodiscard]] bool VolumetricLightingNotifyHistorySubmission(
            const RenderViewHistoryIdentity& identity) noexcept;
        [[nodiscard]] bool VolumetricLightingCanCommitHistoryAfterPresent(
            const RenderViewHistoryIdentity& identity) const noexcept;
        [[nodiscard]] bool VolumetricLightingCommitHistoryAfterPresent(
            const RenderViewHistoryIdentity& identity) noexcept;
        void AmbientOcclusionAbandonQualificationProbe() noexcept;
        [[nodiscard]] bool AmbientOcclusionRequestQualificationProbe() noexcept;
        [[nodiscard]] bool AmbientOcclusionHasPendingQualificationProbe() const noexcept;
        [[nodiscard]] bool AmbientOcclusionCompleteQualificationProbe(
            const RenderSubmissionTracker& tracker,
            RenderAmbientOcclusionExecutionReceipt& receipt) noexcept;
        [[nodiscard]] bool AmbientOcclusionNotifyQualificationProbeSubmission(
            const RenderViewHistoryIdentity& identity,
            const GPUCompletionToken& completion,
            const RenderSubmissionTracker& tracker) noexcept;
        [[nodiscard]] const RenderAmbientOcclusionExecutionReceipt& AmbientOcclusionGetLastExecutionReceipt() const noexcept;
        void PostProcessAbandonTemporalHistoryCandidate() noexcept;
        void PostProcessSetStack(PostProcessStack* stack) noexcept;
        [[nodiscard]] bool PostProcessRequestExposureQualificationProbe() noexcept;
        [[nodiscard]] bool PostProcessRequiresTemporalHistoryCommit() const noexcept;
        [[nodiscard]] bool PostProcessCanCommitTemporalHistoryAfterPresent(
            const RenderViewHistoryIdentity& identity) noexcept;
        [[nodiscard]] bool PostProcessCommitTemporalHistoryAfterPresent(
            const RenderViewHistoryIdentity& identity) noexcept;
        [[nodiscard]] bool PostProcessCompleteExposureQualificationProbe(
            const RenderViewHistoryIdentity& identity,
            RenderPostProcessExecutionReceipt& receipt) noexcept;
        [[nodiscard]] const RenderPostProcessExecutionReceipt& PostProcessGetLastExecutionReceipt() const noexcept;
        [[nodiscard]] const RenderToonOutlineExecutionReceipt& PostProcessGetLastToonOutlineExecutionReceipt() const noexcept;
        [[nodiscard]] const PostProcessStackExecuteStats& PostProcessGetLastPlanStats() const noexcept;
        void ReflectionAbandonSSRQualificationProbe() noexcept;
        [[nodiscard]] bool ReflectionArmSSRQualificationProbe() noexcept;
        [[nodiscard]] bool ReflectionHasPendingSSRQualificationProbe() const noexcept;
        [[nodiscard]] bool ReflectionHasFinalizedSSRComputeStats() const noexcept;
        [[nodiscard]] std::optional<SSRQualificationProbeIdentity> ReflectionGetPendingSSRQualificationProbeIdentity() const noexcept;
        [[nodiscard]] bool ReflectionNotifySSRQualificationProbeSubmission(
            const SSRQualificationProbeIdentity& identity,
            const GPUCompletionToken& completion,
            const RenderSubmissionTracker& tracker) noexcept;
        [[nodiscard]] bool ReflectionMarkSSRQualificationProbePresented(
            const SSRQualificationProbeIdentity& identity) noexcept;
        [[nodiscard]] bool ReflectionPollSSRQualificationProbe(
            const RenderSubmissionTracker& tracker,
            SSRQualificationProbeStats& stats) noexcept;
        [[nodiscard]] const SSRComputeStats& ReflectionGetFinalizedSSRComputeStats() const noexcept;

        template <typename T>
        [[nodiscard]] T* FindFeature() noexcept
        {
            for (IRenderFeature* const feature : m_featureIndex)
            {
                if (T* const typed = dynamic_cast<T*>(feature))
                {
                    return typed;
                }
            }
            return nullptr;
        }

        template <typename T>
        [[nodiscard]] const T* FindFeature() const noexcept
        {
            for (const IRenderFeature* const feature : m_featureIndex)
            {
                if (const T* const typed = dynamic_cast<const T*>(feature))
                {
                    return typed;
                }
            }
            return nullptr;
        }

        [[nodiscard]] bool InitializePostProcess(
            IRHIDevice* device,
            PipelineCache* pipelineCache,
            ResourceViewCache* resourceViewCache);
        [[nodiscard]] PostProcessStack* GetPostProcessStack() noexcept;
        [[nodiscard]] const PostProcessStack*
            GetPostProcessStack() const noexcept;
        OpaqueSceneColorHistory* GetOpaqueSceneColorHistory() noexcept
        { return m_opaqueSceneColorHistory.get(); }
        DiffuseGI* GetDiffuseGI() noexcept { return m_diffuseGI.get(); }
        DiffuseGIHistory* GetDiffuseGIHistory() noexcept { return m_diffuseGIHistory.get(); }
        CoatReflections* GetCoatReflections() noexcept { return m_coat.get(); }
        void ConfigureDiffuseGI(IRHIDevice* device, PipelineCache* pipelines,
            RayTracingSceneManager* scene, RenderResourceRegistry* resources,
            ResourceViewCache* views, RenderSubmissionTracker* submissions);
        bool NotifyDiffuseGISubmission(uint64 frameSequence, const GPUCompletionToken& completion);
        [[nodiscard]] RenderHistoryParticipants GetHistoryParticipants(
            bool rayTracedReflectionRequired) const;
        [[nodiscard]] bool CanCommitPresentedHistory(
            const RenderHistoryParticipants& required,
            const RenderViewHistoryIdentity& identity);
        /** Predict the post-Present receipt on a copy without consuming any candidate. */
        [[nodiscard]] bool ProjectPresentedHistory(
            const RenderHistoryParticipants& required,
            const RenderViewHistoryIdentity& identity,
            RenderExecutionReceipt& receipt);
        void CommitPresentedHistory(RenderHistoryParticipants& pending,
                                    const RenderViewHistoryIdentity& identity);
        void AbandonPresentedHistory(const RenderHistoryParticipants& pending,
                                     const RenderViewHistoryIdentity* identity);
        void AbandonIndirectHistoryCandidates() noexcept;
        [[nodiscard]] bool NotifyLightingHistorySubmission(const RenderViewHistoryIdentity* identity);
        [[nodiscard]] bool NotifyRayTracingPassSubmission(
            const RenderPassRecordIdentity& recordIdentity, const GPUCompletionToken& completion,
            const RenderViewHistoryIdentity* historyIdentity, bool hasHybridPlan,
            bool hybridReflectionRecorded, bool& submissionAccepted);

        void AbandonDiffuseGIRecording();
        std::shared_ptr<LocalShadowPass> BeginLocalShadowRecording();
        LocalShadowPass* GetLocalShadowRecording() const noexcept { return m_localShadowRecording.get(); }
        void ResetLocalShadowRecording() noexcept { m_localShadowRecording.reset(); }
        void Shutdown() noexcept;

    private:
        std::unique_ptr<DefaultRenderPassBundle> m_passBundle;
        std::unique_ptr<RenderFeatureRegistry> m_featureRegistry;
        std::vector<IRenderFeature*> m_featureIndex;
        std::vector<RenderFeatureFactory> m_moduleFeatures;
        std::optional<RenderFeatureServices> m_moduleFeatureServices;
        std::unique_ptr<PostProcessStack> m_postProcessStack;
        std::unique_ptr<OpaqueSceneColorHistory> m_opaqueSceneColorHistory;
        std::unique_ptr<DiffuseGI> m_diffuseGI;
        std::unique_ptr<DiffuseGIHistory> m_diffuseGIHistory;
        std::unique_ptr<CoatReflections> m_coat;
        std::shared_ptr<LocalShadowPass> m_localShadowRecording;
        bool m_defaultPassBundleInstalled = false;
    };
} // namespace RVX
