#pragma once

#include "Render/Renderer/SceneRendererTypes.h"

namespace RVX
{
    class GPUCulling;
    class GPUSceneUpdate;
    class GPUSceneUploader;
    class RenderScene;
    struct RenderPassRecordIdentity;
    struct RenderPassRecordResults;

    /** Projects persistent mutation and binding evidence at exact Present. */
    class SceneRendererEvidence final
    {
    public:
        void UpdateLiveMutationEvidence(
            const RenderScene& scene, const GPUSceneUpdate* gpuSceneUpdate,
            const GPUSceneUploader* gpuSceneUploader, const GPUCulling* depthCulling,
            const GPUCulling* opaqueCulling,
            const DirectRasterMutationSnapshot& direct);
        void FreezeMutationEvidenceForPresentedFrame(
            RenderScene& scene, SceneRendererFrameDiagnostics& frameDiagnostics,
            SceneRendererToolDiagnosticsSnapshot& toolDiagnostics, bool sceneQualified);
        void FreezePresentedMaterialBindingsForPresentedFrame(
            uint64 presentationSequence, bool submissionQualified,
            const RenderPassRecordResults* activeResults,
            const RenderPassRecordIdentity& activeIdentity,
            SceneRendererFrameDiagnostics& frameDiagnostics,
            SceneRendererToolDiagnosticsSnapshot& toolDiagnostics);

        void ClearPresentedBindings();
        void ResetDeviceEvidence() noexcept;
        void ProjectPresentedBindings(SceneRendererFrameDiagnostics& diagnostics) const;
        [[nodiscard]] const RenderMutationEvidenceDiagnostics&
        GetCompletedMutationEvidence() const noexcept
        {
            return m_completedMutationEvidence;
        }

    private:
        friend class SceneRendererTestAccess;

        void AdvanceMutationEpoch() noexcept;

        RenderMutationEvidenceDiagnostics m_liveMutationEvidence{};
        RenderMutationEvidenceDiagnostics m_lastObservedMutationEvidence{};
        RenderMutationEvidenceDiagnostics m_completedMutationEvidence{};
        bool m_directTotalsSaturated = false;
        bool m_completedPresentedMaterialBindingsAvailable = false;
        bool m_completedPresentedMaterialBindingsOverflow = false;
        std::vector<RenderPresentedMaterialBindingReceipt>
            m_completedPresentedMaterialBindings{};
        bool m_completedPresentedSkinningPalettesAvailable = false;
        bool m_completedPresentedSkinningPalettesOverflow = false;
        std::vector<RenderPresentedSkinningPaletteReceipt>
            m_completedPresentedSkinningPalettes{};
        uint64 m_mutationEvidenceEpoch = 1;
        uint64 m_completedPresentationCount = 0;
        bool m_completedPresentationCountSaturated = false;
    };
} // namespace RVX
