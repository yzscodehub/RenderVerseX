#pragma once

#include "Render/GPUDriven/GPUCulling.h"
#include "Render/GPUDriven/GPUDrivenPolicy.h"
#include "Render/Policy/RenderPolicyDiagnostics.h"
#include "Render/Submission/RenderInstanceBatchPlan.h"

#include <array>
#include <span>

namespace RVX
{
    class FrameInstanceBatchCache;
    struct PreparedSceneDraws;
    struct RenderViewDrawPlan;

    struct FramePolicyPass
    {
        bool requested = false;
        bool supported = false;
    };

    struct FramePolicyLane
    {
        FramePolicyPass pass{};
        GPUCullingExecutionDecision execution{};
        bool ownerAvailable = false;
        bool rasterPipelineReady = false;
        bool gpuSceneReady = false;
    };

    /** Per-view probes only. No resource ownership or prior-frame policy. */
    struct FramePolicyInput
    {
        RenderFramePolicyRequest request{};
        uint32 viewOrdinal = 0;
        RenderInstancingMode instancingMode = RenderInstancingMode::Disabled;
        bool distanceCulling = false;
        RenderCapabilitySnapshot capabilities{};
        GPUDrivenBackendQualification qualification{};
        FramePolicyLane depth{};
        FramePolicyLane opaque{};
        FramePolicyPass shadow{};
        FramePolicyPass transparent{};
        bool gpuSceneAvailable = false;
        bool gpuSceneRasterReady = false;
        uint64 requiredResidentVersion = 0;
        RenderPolicyReadiness residentReadiness = RenderPolicyReadiness::Unavailable;
    };

    struct FramePolicyResult
    {
        RenderPolicyDiagnostics diagnostics{};
        SceneRenderInstanceBatchPlans instanceBatches{};
    };

    class FramePolicyCompiler final
    {
    public:
        /** One view and target format. Geometry and material identities can
         * differ across hundreds of groups using the same raster pipeline. */
        template<typename Probe>
        [[nodiscard]] static bool ProbeOpaquePipelines(
            std::span<const RenderDrawGroupRange> groups, RHIFormat format, Probe&& probe)
        {
            if (format == RHIFormat::Unknown)
                return false;
            struct Variant
            {
                MaterialPipelineVariant material;
                MaterialCullMode cull;
                bool reversed;
                bool operator==(const Variant&) const = default;
            };
            // Three supported variants, two cull modes and two windings.
            // Additional future variants simply use the ordinary lookup.
            std::array<Variant, 12> ready{};
            size_t count = 0;
            for (const auto& group : groups)
            {
                const auto& pipeline = group.key.pipeline;
                const Variant key{pipeline.materialVariant, pipeline.cullMode, pipeline.reverseWinding != 0};
                size_t index = 0;
                while (index < count && ready[index] != key)
                    ++index;
                if (index != count)
                    continue;
                if (!probe(key.material, format, key.cull, key.reversed))
                    return false;
                if (count < ready.size())
                    ready[count++] = key;
            }
            return true;
        }

        [[nodiscard]] static FramePolicyResult Compile(
            const FramePolicyInput& frame,
            const SceneMeshPassPreparation& preparation,
            const RenderViewDrawPlan& drawPlan,
            const RenderVisibilityResult& visibility);

        /** The renderer owns the resulting plans until the next prepare or clear. */
        [[nodiscard]] static RenderPolicyDiagnostics Compile(
            const FramePolicyInput& frame,
            const SceneMeshPassPreparation& preparation,
            const RenderViewDrawPlan& drawPlan,
            const RenderVisibilityResult& visibility,
            FrameInstanceBatchCache& cache);

        [[nodiscard]] static GPUDrivenPolicyDecision Project(
            const RenderPolicyDiagnostics& diagnostics) noexcept;

    private:
        friend class SceneRenderer;
        friend class SceneRendererTestAccess;
        [[nodiscard]] static RenderPolicyDiagnostics Compile(
            const FramePolicyInput& frame,
            const PreparedSceneDraws& draws,
            FrameInstanceBatchCache& cache);
    };
} // namespace RVX
