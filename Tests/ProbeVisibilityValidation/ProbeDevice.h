#pragma once

#include "RayTracing/ResidentProbePasses.h"
#include "Render/Context/RenderContext.h"

#include <array>
#include <memory>
#include <span>

namespace RVX::Test
{
    using ProbeWord = std::array<float32, 4>;
    class ProbeWindow;

    // The legacy comparisons are synchronous. The resident graph uses the
    // same device through Context() and owns its normal in-flight frame slots.
    class ProbeDevice final
    {
    public:
        ProbeDevice();
        ~ProbeDevice();

        void Initialize();
        void OpenSurface();
        [[nodiscard]] RenderContext& Context() { return m_context; }
        [[nodiscard]] RHIAccelerationStructureRef Tlas() const { return m_tlas; }
        [[nodiscard]] RHIAccelerationStructureRef Blas() const { return m_blas; }
        [[nodiscard]] ResidentProbeKernels Kernels() const { return m_kernels; }
        [[nodiscard]] RHIPipelineRef InvalidReduction() const { return m_invalidReduction; }
        void SetGeometry(std::span<const std::array<float32, 3>> vertices);
        void Dispatch(std::span<const ProbeWord> input,
                      std::array<uint32, 4> constants,
                      std::span<ProbeWord> output,
                      double& gpuMs);
        // Mode 5 only. Each output contains radiance, ray count, invalid tile
        // count and processed tile count for one receiver.
        void DispatchReduced(std::span<const ProbeWord> input,
                             std::array<uint32, 4> constants,
                             std::span<ProbeWord> output,
                             double& gpuMs);
        void Validate();
        [[nodiscard]] uint64 GeometryGeneration() const { return m_geometryGeneration; }

    private:
        void DispatchImpl(std::span<const ProbeWord> input,
                          std::array<uint32, 4> constants,
                          std::span<ProbeWord> output,
                          double& gpuMs, bool reduce);
        void SubmitAndWait(RHICommandContext& commands);

        // RenderContext destroys the swap chain before the HWND is released.
        std::unique_ptr<ProbeWindow> m_window;
        RenderContext m_context;
        IRHIDevice* m_device = nullptr;
        RHIFenceRef m_fence;
        RHIDescriptorSetLayoutRef m_descriptorLayout;
        RHIPipelineLayoutRef m_pipelineLayout;
        RHIPipelineRef m_pipeline;
        RHIShaderTableRef m_shaderTable;
        RHIDescriptorSetLayoutRef m_reduceDescriptorLayout;
        RHIPipelineLayoutRef m_reducePipelineLayout;
        RHIPipelineRef m_reducePipeline;
        RHIPipelineLayoutRef m_residentPipelineLayout;
        ResidentProbeKernels m_kernels;
        RHIPipelineRef m_invalidReduction;
        RHIQueryPoolRef m_timestamps;
        RHIAccelerationStructureRef m_blas;
        RHIAccelerationStructureRef m_tlas;
        uint64 m_geometryGeneration = 0;
    };
}
