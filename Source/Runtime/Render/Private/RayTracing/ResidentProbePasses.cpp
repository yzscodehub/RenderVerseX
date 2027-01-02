#include "RayTracing/ResidentProbePasses.h"

#include <array>
#include <bit>

namespace RVX
{
    namespace
    {
        constexpr uint32 RVX_PROBE_ANCHORS = 41;
        constexpr uint32 RVX_PROBE_TILES_PER_SITE = 32 * 32;
        using ProbeConstants = std::array<uint32, 4>;

        bool IsSameGraphRange(const RGBufferHandle& a, const RGBufferHandle& b)
        {
            return a.index == b.index &&
                   a.graphIdentity == b.graphIdentity &&
                   a.recordingGeneration == b.recordingGeneration &&
                   a.hasRange == b.hasRange &&
                   (!a.hasRange ||
                    (a.rangeOffset == b.rangeOffset && a.rangeSize == b.rangeSize));
        }

        struct ComputeData
        {
            RGBufferHandle input;
            RGBufferHandle auxiliary;
            RGBufferHandle output;
        };

        void RecordComputePass(RenderGraph& graph, IRHIDevice& device, const char* name,
                               RHIPipelineRef pipeline, RHIDescriptorSetLayoutRef layout, RHIPipelineLayoutRef pipelineLayout,
                               RGBufferHandle input, RGBufferHandle auxiliary,
                               RGBufferHandle output, ProbeConstants constants, uint32 groups)
        {
            graph.AddPass<ComputeData>(
                name, RenderGraphPassType::Compute, RenderGraphQueueAffinity::Graphics,
                [input, auxiliary, output](RenderGraphBuilder& builder, ComputeData& data)
                {
                    const auto srv =
                        MakeRGAccessDesc(RHIResourceState::ShaderResource, RHIShaderStage::Compute);
                    data.input = builder.Read(input, srv);
                    data.auxiliary = IsSameGraphRange(input, auxiliary)
                        ? data.input : builder.Read(auxiliary, srv);
                    data.output = builder.Write(output, MakeRGAccessDesc(
                        RHIResourceState::UnorderedAccess, RHIShaderStage::Compute,
                        RHIDiscardIntent::Preserve));
                },
                [&device, name, pipeline, layout, pipelineLayout, constants, groups](
                    const ComputeData& data, RenderGraphPassContext& pass)
                {
                    auto* inputBuffer = pass.GetBuffer(data.input);
                    auto* auxiliaryBuffer = pass.GetBuffer(data.auxiliary);
                    auto* outputBuffer = pass.GetBuffer(data.output);
                    if (!inputBuffer || !auxiliaryBuffer || !outputBuffer || !layout || !pipeline ||
                        groups == 0 || outputBuffer == inputBuffer || outputBuffer == auxiliaryBuffer)
                    {
                        pass.MarkExecutionFailed("Resident probe compute bindings are unavailable or aliased");
                        return;
                    }

                    const auto range =
                        pass.UploadConstants(device, constants.data(), sizeof(constants), name);
                    if (!range)
                    {
                        pass.MarkExecutionFailed("Resident probe compute constants could not be uploaded");
                        return;
                    }
                    RHIDescriptorSetDesc bindings;
                    bindings.SetLayout(layout.Get())
                        .BindBuffer(0, inputBuffer)
                        .BindBuffer(1, auxiliaryBuffer)
                        .BindBuffer(2, outputBuffer)
                        .BindBuffer(3, range.buffer, range.offset, range.size);
                    const auto descriptor = device.CreateDescriptorSet(bindings);
                    if (!descriptor || !descriptor->IsReadyForBinding(layout.Get()) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(descriptor)) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(layout)) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(pipelineLayout)) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(pipeline)))
                    {
                        pass.MarkExecutionFailed("Resident probe compute descriptors could not be retained");
                        return;
                    }

                    auto& commands = pass.Commands();
                    commands.SetPipeline(pipeline.Get());
                    commands.SetDescriptorSet(0, descriptor.Get());
                    commands.Dispatch(groups, 1, 1);
                });
        }

        struct TraceData
        {
            RGBufferHandle storage;
            RGBufferHandle planned;
            RGBufferHandle tiles;
        };

        void RecordTracePass(RenderGraph& graph, IRHIDevice& device,
                             const ResidentProbeKernels& kernels,
                             const ResidentProbeScene& scene,
                             const ResidentProbeSlice& slice)
        {
            graph.AddPass<TraceData>(
                "ProbeTrace", RenderGraphPassType::RayTracing, RenderGraphQueueAffinity::Graphics,
                [storage = scene.storage, planned = slice.planned, tiles = slice.tiles](
                    RenderGraphBuilder& builder, TraceData& data)
                {
                    constexpr auto stages = RHIShaderStage::AllRayTracing;
                    data.storage = builder.Read(storage, MakeRGAccessDesc(
                        RHIResourceState::AccelerationStructureRead, stages));
                    data.planned = builder.Read(planned, MakeRGAccessDesc(
                        RHIResourceState::ShaderResource, stages));
                    data.tiles = builder.Write(tiles, MakeRGAccessDesc(
                        RHIResourceState::UnorderedAccess, stages));
                },
                [&device, layout = kernels.traceLayout, pipeline = kernels.trace, pipelineLayout = kernels.tracePipelineLayout,
                 table = kernels.table, tlas = scene.tlas,
                 bottomLevels = scene.bottomLevels, count = slice.count](
                    const TraceData& data, RenderGraphPassContext& pass)
                {
                    auto* storage = pass.GetBuffer(data.storage);
                    auto* planned = pass.GetBuffer(data.planned);
                    auto* tiles = pass.GetBuffer(data.tiles);
                    if (!storage || !planned || !tiles || !tlas || !layout || !pipeline || !table ||
                        storage != tlas->GetStorageBuffer() ||
                        table->GetRayTracingPipeline() != pipeline.Get() ||
                        count == 0 || count > 32)
                    {
                        pass.MarkExecutionFailed("Resident probe trace inputs do not match the recorded scene");
                        return;
                    }
                    constexpr ProbeConstants constants{6, 32, 16, 0};
                    const auto range = pass.UploadConstants(
                        device, constants.data(), sizeof(constants), "ProbeTrace");
                    if (!range)
                    {
                        pass.MarkExecutionFailed("Resident probe trace constants could not be uploaded");
                        return;
                    }

                    RHIDescriptorSetDesc bindings;
                    bindings.SetLayout(layout.Get())
                        .BindAccelerationStructure(0, tlas.Get())
                        .BindBuffer(1, tiles)
                        .BindBuffer(2, range.buffer, range.offset, range.size)
                        .BindBuffer(3, planned);
                    const auto descriptor = device.CreateDescriptorSet(bindings);
                    if (!descriptor || !descriptor->IsReadyForBinding(layout.Get()) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(descriptor)) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(layout)) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(pipelineLayout)) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(pipeline)) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(table)) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(tlas)))
                    {
                        pass.MarkExecutionFailed("Resident probe trace resources could not be retained");
                        return;
                    }
                    for (const auto& blas : bottomLevels)
                    {
                        if (!blas || !pass.RetainSubmissionResource(Ref<RefCounted>(blas)))
                        {
                            pass.MarkExecutionFailed("Resident probe instance geometry could not be retained");
                            return;
                        }
                    }

                    auto& commands = pass.Commands();
                    commands.SetPipeline(pipeline.Get());
                    commands.SetDescriptorSet(0, descriptor.Get());
                    commands.DispatchRays({table.Get(), count * RVX_PROBE_TILES_PER_SITE, 1, 1});
                });
        }
    }

    void RecordResidentProbeUpdate(RenderGraph& graph, IRHIDevice& device,
                                   const ResidentProbeKernels& kernels,
                                   const ResidentProbeScene& scene,
                                   const ResidentProbeSlice& slice)
    {
        const ProbeConstants constants{slice.first, slice.count, slice.packed ? 1u : 0u,
                                       slice.speculative ? 1u : 0u};
        const auto planningInput = slice.packed ? slice.workList :
            (slice.first < RVX_PROBE_ANCHORS ? slice.sites : slice.radiance);
        const auto reductionInput = slice.packed ? slice.workList : slice.sites;
        RecordComputePass(graph, device, "ProbePlan", kernels.plan, kernels.computeLayout,
                          kernels.computePipelineLayout,
                          slice.sites, planningInput, slice.planned, constants, 1);
        RecordTracePass(graph, device, kernels, scene, slice);
        RecordComputePass(graph, device, "ProbeReduce", kernels.reduce, kernels.computeLayout,
                          kernels.computePipelineLayout,
                          slice.tiles, reductionInput, slice.radiance, constants, slice.count);
        if (slice.classify)
        {
            RecordComputePass(graph, device, "ProbeCompact", kernels.compact, kernels.computeLayout,
                              kernels.computePipelineLayout,
                              slice.sites, slice.radiance, slice.workList, {}, 1);
            RecordComputePass(graph, device, "ProbeScatter", kernels.scatter, kernels.computeLayout,
                              kernels.computePipelineLayout,
                              slice.workList, slice.workList, slice.radiance, {}, 1);
        }
    }

    void RecordResidentProbeResolve(RenderGraph& graph, IRHIDevice& device,
                                    const ResidentProbeKernels& kernels,
                                    RGBufferHandle sites, RGBufferHandle radiance,
                                    RGBufferHandle output, bool available, bool validate,
                                    float32 scale, float32 fallback, RGBufferHandle classification)
    {
        const bool classify = classification.IsValid();
        const ProbeConstants constants{
            std::bit_cast<uint32>(scale), std::bit_cast<uint32>(fallback),
            classify ? 3u : validate ? 2u : available ? 1u : 0u, 0};
        RecordComputePass(graph, device, "ProbeResolve", kernels.resolve, kernels.computeLayout,
                          kernels.computePipelineLayout,
                          (available || validate || classify) ? radiance : sites,
                          classify ? classification : sites, output, constants, 1);
    }
}
