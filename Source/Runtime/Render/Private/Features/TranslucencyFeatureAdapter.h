#pragma once

/**
 * @file TranslucencyFeatureAdapter.h
 * @brief Recipe-neutral translucency composition after Sky and Water.
 */

#include "Render/Features/IRenderFeature.h"
#include "Render/Passes/RenderPassRecordContext.h"

#include <string>
#include <memory>
#include <vector>

namespace RVX
{
    class DefaultRenderPassBundle;
    class PipelineCache;

    struct TranslucencyFeaturePassChainStats
    {
        uint64 frameSequence = 0;
        uint32 sortedEntryCount = 0;
        uint32 additiveEntryCount = 0;
        size_t registeredPassCount = 0;
        size_t graphPassCount = 0;
        size_t skippedDisabledPassCount = 0;
        size_t skippedUnsupportedPassCount = 0;
        std::vector<RenderPassStatus> passStatuses{};
        std::vector<std::string> graphPassNames{};
        std::vector<std::string> unsupportedPassNames{};
    };

    /** @brief Draws transparent meshes and the transparent draws of modules in one order, for every raster recipe. */
    class TranslucencyFeatureAdapter final : public IRenderFeature
    {
    public:
        explicit TranslucencyFeatureAdapter(
            DefaultRenderPassBundle* passBundle,
            PipelineCache* pipelineCache = nullptr) noexcept;

        void SetRecordContext(RenderPassRecordContext context);

        [[nodiscard]] RenderFeatureDescriptor Describe() const override;
        void Prepare(const RenderFeatureContext& context) override;
        [[nodiscard]] RenderFeatureReadiness ResolveReadiness() const override;
        void AddPasses(RenderFeatureGraphBuilder& builder,
                       RenderGraphBlackboard& blackboard) override;
        [[nodiscard]] RenderFeatureExecutionReceipt CollectReceipt()
            const override;

        [[nodiscard]] const TranslucencyFeaturePassChainStats&
        GetPassChainStats() const noexcept
        {
            return m_lastPassChainStats;
        }

        [[nodiscard]] const RenderFeatureReadiness& GetLastReadiness()
            const noexcept
        {
            return m_readiness;
        }

    private:
        [[nodiscard]] bool HasMatchingRecordContext(
            const RenderFeatureContext& context) const noexcept;
        [[nodiscard]] bool HasValidLightingPlan(
            const RenderFeatureContext& context) const noexcept;
        /** Returns the problem, empty if every mesh can be drawn. */
        [[nodiscard]] std::string CountDraws();
        void SetCompositionFailure(std::string diagnostic);

        DefaultRenderPassBundle* m_passBundle = nullptr;
        PipelineCache* m_pipelineCache = nullptr;
        RenderPassRecordContext m_recordContext{};
        RenderFeatureContext m_preparedContext{};
        TranslucencyFeaturePassChainStats m_lastPassChainStats{};
        mutable RenderFeatureExecutionReceipt m_lastReceipt{};
        RenderFeatureReadiness m_readiness{};
        bool m_hasRecordContext = false;
    };
} // namespace RVX
