#pragma once

#include "RayTracing/CoatHistory.h"
#include "RayTracing/CoatSettings.h"
#include "RayTracing/IncidentObserver.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Pipelines/RayTracingPipelines.h"

#include <array>
#include <memory>

namespace RVX
{
    struct CoatFilterInputs
    {
        IRHIDevice* device = nullptr;
        RHIPipelineRef pipeline;
        RHIDescriptorSetLayoutRef layout;
        RayTracingPipelineDependencies dependencies;
        RenderPassRecordIdentity recording{};
        CoatHistoryFrame frame{};
        Mat4 previousJittered = Mat4Identity();
        Vec2 inverseFocalLength{};
        RGTextureHandle raw{}, depth{}, guide{}, material{}, response{}, route{}, scene{}, baseline{};
        RGBufferHandle exposure{}, counters{};
        uint32 materialCount = 0;
        CoatSettings settings{};
        bool previousOffered = false;
        std::shared_ptr<IIncidentObserver> observer;
    };

    // A coat is not diffuse irradiance. The two signals share the presentation
    // decision, never a texture, history count or reconstruction footprint.
    class CoatFilter final
    {
    public:
        CoatFilter() = default;
        CoatFilter(const CoatFilter&) = delete;
        CoatFilter& operator=(const CoatFilter&) = delete;

        [[nodiscard]] static RHIDescriptorSetLayoutDesc Layout();
        [[nodiscard]] bool Record(RenderFeatureGraphBuilder& graph, const CoatFilterInputs& in,
                                  RGTextureHandle& resolved);
        [[nodiscard]] bool CanCommit(const RenderViewHistoryIdentity& identity) const noexcept;
        void Commit(const RenderViewHistoryIdentity& identity) noexcept;
        void Abandon() noexcept;
        void Shutdown() noexcept;

    private:
        struct Receipt;
        struct Pass;
        struct Slot
        {
            RHITextureRef radiance;
            RHITextureRef surface;
        };

        [[nodiscard]] bool EnsureStorage(IRHIDevice& device, RenderOutputExtent size);
        static void Execute(const Pass& pass, RenderGraphPassContext& context);

        IRHIDevice* m_device = nullptr;
        RenderOutputExtent m_size{};
        std::array<Slot,2> m_history{};
        uint32 m_read = 0;
        bool m_initialized = false;
        CoatHistoryFrame m_prior{}, m_recorded{};
        std::shared_ptr<Receipt> m_pending;
    };
}
