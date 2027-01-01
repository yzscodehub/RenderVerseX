#pragma once

#include "Features/DiffuseGIFrameRecorder.h"
#include "Features/IndirectLighting.h"
#include "Render/Features/IRenderFeature.h"

namespace RVX
{
    /** Owns GI recording and exposes the exact HDR input to reflection resolve. */
    class DiffuseGIFeatureAdapter final : public IRenderFeature
    {
    public:
        explicit DiffuseGIFeatureAdapter(DiffuseGI* transport = nullptr,
                                         DiffuseGIHistory* history = nullptr) noexcept;
        void SetRecordContext(RenderPassRecordContext context);
        [[nodiscard]] RenderFeatureDescriptor Describe() const override;
        void Prepare(const RenderFeatureContext& context) override;
        [[nodiscard]] RenderFeatureReadiness ResolveReadiness() const override;
        void AddPasses(RenderFeatureGraphBuilder& builder,
                       RenderGraphBlackboard& blackboard) override;
        void OnGraphExecutionFinalized(
            const RenderFeatureGraphExecutionEvidence& evidence) override;
        [[nodiscard]] RenderFeatureExecutionReceipt CollectReceipt() const override;

    private:
        void SetCompositionFailure(std::string diagnostic);

        DiffuseGIFrameRecorder m_recorder;
        RenderPassRecordContext m_recordContext{};
        RenderFeatureContext m_preparedContext{};
        RenderFeatureReadiness m_readiness{};
        size_t m_recordedPassCount = 0;
        bool m_hasOwners = false;
        bool m_outputPublished = false;
    };
}
