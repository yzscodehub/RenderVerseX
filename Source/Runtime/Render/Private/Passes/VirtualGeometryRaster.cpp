#include "Passes/VirtualGeometryRaster.h"

#include "Resources/RenderResourceRegistry.h"
#include "RHI/RHIIndirectExecution.h"
#include "ShaderContracts/ShaderProgramProvider.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <utility>

namespace RVX
{
namespace
{
    constexpr uint32 RVX_CULL_WIDTH = 64;
    constexpr uint32 RVX_BLOCK_SIZE = 256;
    constexpr uint32 RVX_COMPACT_WIDTH = RVX_BLOCK_SIZE / 2;
    // The current RHI does not expose the Vulkan device's storage range.
    // Limit full-view descriptors to the portable bound.
    constexpr uint64 RVX_STORAGE_RANGE = 128ull * 1024ull * 1024ull;
    constexpr uint32 RVX_COMMAND_BYTES = sizeof(IndirectDrawIndexedCommand);
    constexpr char RVX_CULL_PASS[] = "VirtualGeometryCullLeaves";
    constexpr char RVX_COMPACT_PASS[] = "VirtualGeometryCompactTriangles";

    struct CullConstants
    {
        float32 rows[4][4]{};
        float32 magnitudes[4][4]{};
        float32 transformGuard[4]{};
    };
    static_assert(sizeof(CullConstants) == 144);

    bool SetCullTransform(const Mat4& world, const Mat4& viewProjection, CullConstants& constants)
    {
        const Mat4 localToClip = viewProjection * world;
        for (int column = 0; column < 4; ++column)
        {
            for (int row = 0; row < 4; ++row)
            {
                const float32 clip = localToClip[column][row];
                if (!std::isfinite(clip) || !std::isfinite(world[column][row]) ||
                    !std::isfinite(viewProjection[column][row]))
                    return false;
                constants.rows[row][column] = clip;

                // Bound the two raster dot products before cancellation. The
                // combined row alone loses the size of the translated terms.
                double magnitude = 0;
                for (int component = 0; component < 4; ++component)
                    magnitude += std::abs(double(viewProjection[component][row])) *
                                 std::abs(double(world[column][component]));
                const auto bound = magnitude > std::numeric_limits<float32>::max()
                    ? std::numeric_limits<float32>::infinity()
                    : static_cast<float32>(magnitude);
                constants.magnitudes[row][column] = (std::max)(std::abs(clip), bound);
                constants.transformGuard[column] = (std::max)({
                    constants.transformGuard[column], std::abs(world[column][row]),
                    constants.magnitudes[row][column]});
            }
        }
        return true;
    }

    struct ComputeProgram
    {
        RHIShaderRef shader;
        RHIDescriptorSetLayoutRef bindings;
        RHIPipelineLayoutRef layout;
        RHIPipelineRef pipeline;

        bool Create(IRHIDevice& device, IShaderProgramProvider& provider, bool cull)
        {
            ShaderProgramRequest request;
            request.logicalAssetId = "Geometry/VirtualGeometry.hlsl";
            request.stage = RHIShaderStage::Compute;
            request.entryPoint = cull ? "CSCullLeaves" : "CSCompactTriangles";
            request.backend = device.GetBackendType();
            auto result = provider.Load(device, request);
            if (!result.Succeeded())
                return false;
            shader = std::move(result.shader);

            constexpr auto stage = RHIShaderStage::Compute;
            RHIDescriptorSetLayoutDesc entries;
            if (cull)
            {
                entries.AddBinding(0, RHIBindingType::UniformBuffer, stage);
                entries.AddBinding(1, RHIBindingType::ShaderResourceBuffer, stage);
                entries.AddBinding(2, RHIBindingType::StorageBuffer, stage);
            }
            else
            {
                entries.AddBinding(3, RHIBindingType::ShaderResourceBuffer, stage);
                entries.AddBinding(4, RHIBindingType::ShaderResourceBuffer, stage);
                entries.AddBinding(5, RHIBindingType::StorageBuffer, stage);
                entries.AddBinding(6, RHIBindingType::StorageBuffer, stage);
            }
            bindings = device.CreateDescriptorSetLayout(entries);
            if (!bindings)
                return false;
            RHIPipelineLayoutDesc layoutDesc;
            layoutDesc.setLayouts = {bindings.Get()};
            layout = device.CreatePipelineLayout(layoutDesc);
            if (!layout)
                return false;
            RHIComputePipelineDesc desc;
            desc.pipelineLayout = layout.Get();
            desc.computeShader = shader.Get();
            desc.debugName = cull ? RVX_CULL_PASS : RVX_COMPACT_PASS;
            pipeline = device.CreateComputePipeline(desc);
            return pipeline.Get() != nullptr;
        }

        bool Dispatch(IRHIDevice& device, RenderGraphPassContext& context,
                      const RHIDescriptorSetDesc& desc, uint32 groups) const
        {
            auto set = device.CreateDescriptorSet(desc);
            if (!set || !set->IsReadyForBinding(bindings.Get()) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(shader)) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(bindings)) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(layout)) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(pipeline)) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(set)))
                return false;
            auto& commands = context.Commands();
            commands.SetPipeline(pipeline.Get());
            commands.SetDescriptorSet(0, set.Get());
            commands.Dispatch(groups, 1, 1);
            return true;
        }
    };

    bool IsSource(const RHIBuffer* buffer, const UploadByteRange& range,
                  uint32 stride, const RHIBufferAccessSnapshot& access)
    {
        // Payload offsets are CPU offsets. Both committed SRVs start at zero.
        return buffer && buffer->GetResourceInstanceId().IsValid() && range.size && range.stride == stride && range.size % stride == 0 &&
            buffer->GetSize() == range.size && buffer->GetStride() == stride &&
            HasFlag(buffer->GetUsage(), RHIBufferUsage::ShaderResource) &&
            HasFlag(buffer->GetUsage(), RHIBufferUsage::Structured) &&
            access == MakeRHIBufferAccessSnapshot(RHIResourceState::Common, RHIShaderStage::All,
                                                  GPUQueueDomain::Graphics, RHIContentValidity::Valid);
    }

    RGBufferHandle CreateWords(RenderGraph& graph, uint64 bytes, RHIBufferUsage usage, const char* name)
    {
        RHIBufferDesc desc;
        desc.size = bytes;
        desc.stride = sizeof(uint32);
        desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess |
                     RHIBufferUsage::CopySrc | usage;
        desc.debugName = name;
        return graph.CreateBuffer(desc, RenderWorkClass::Geometry);
    }
}

struct VirtualGeometryRaster::Pipelines
{
    IRHIDevice* device = nullptr;
    ComputeProgram cull;
    ComputeProgram compact;
};

// The graph orders the three Graphics callbacks through two RAW edges.
// Semantic failure does not cancel downstream callbacks, so also gate CPU
// recording explicitly. No state is reused across graph definitions.
struct VirtualGeometryRecording
{
    std::atomic<bool> culled{false};
    std::atomic<bool> compacted{false};
};

bool VirtualGeometryRasterOutput::ReadyForDraw() const noexcept
{
    return m_recording && m_recording->compacted.load(std::memory_order_acquire);
}

bool VirtualGeometryRaster::Initialize(IRHIDevice& device, IShaderProgramProvider& provider)
{
    m_pipelines.reset();
    const auto backend = device.GetBackendType();
    const auto& caps = device.GetCapabilities();
    const auto& indirect = caps.indexedIndirectExecution;
    if ((backend != RHIBackendType::DX12 && backend != RHIBackendType::Vulkan) ||
        !caps.supportsComputePipeline || caps.maxComputeWorkGroupSize[0] < RVX_COMPACT_WIDTH ||
        !caps.maxComputeWorkGroupCount || !indirect.supportsFixedCount || !indirect.maxDrawCount ||
        indirect.indexedCommandSize != RVX_COMMAND_BYTES || indirect.minCommandStride > RVX_COMMAND_BYTES ||
        !indirect.commandStrideAlignment || RVX_COMMAND_BYTES % indirect.commandStrideAlignment ||
        !indirect.argumentOffsetAlignment || indirect.requiredArgumentState != RHIResourceState::IndirectArgument)
        return false;

    auto programs = std::make_shared<Pipelines>();
    programs->device = &device;
    if (!programs->cull.Create(device, provider, true) || !programs->compact.Create(device, provider, false))
        return false;
    m_pipelines = std::move(programs);
    return true;
}

bool VirtualGeometryRaster::IsReady() const noexcept
{
    return m_pipelines != nullptr;
}

bool VirtualGeometryRaster::AddPasses(RenderGraph& graph, const RenderResourceRegistry& registry,
                                     RenderResourceHandle mesh, uint64 expectedContentRevision,
                                      const Mat4& world, const Mat4& viewProjection,
                                      VirtualGeometryRasterOutput& out)
{
    out = {};
    const auto programs = m_pipelines;
    if (!programs || !SupportsWorld(world) || !mesh.IsValid() || !expectedContentRevision ||
        registry.GetContentRevision(mesh) != expectedContentRevision)
        return false;

    // Resolve both streams together on the registry owner. A borrowed pair
    // supplied by another recording could mix generations or source meshes.
    const auto resolved = registry.ResolveVirtualGeometryBuffers(mesh);
    if (!resolved)
        return false;
    const auto& source = *resolved;
    const auto& vg = source.metadata;
    if (source.leaves == source.triangles || !vg.streamGeneration ||
        vg.meshIndex == RVX_INVALID_INDEX || vg.materialId == RVX_INVALID_INDEX ||
        vg.firstPage == RVX_INVALID_INDEX || !vg.pageCount ||
        !IsSource(source.leaves, vg.leaves, sizeof(VirtualGeometryUploadLeaf), source.leavesAccess) ||
        !IsSource(source.triangles, vg.triangles, sizeof(VirtualGeometryUploadTriangle), source.trianglesAccess) ||
        source.leaves->GetResourceInstanceId() == source.triangles->GetResourceInstanceId())
        return false;

    const uint64 leaves = vg.leaves.size / sizeof(VirtualGeometryUploadLeaf);
    const uint64 faces = vg.triangles.size / sizeof(VirtualGeometryUploadTriangle);
    const uint64 groups = (leaves + RVX_CULL_WIDTH - 1) / RVX_CULL_WIDTH;
    const uint64 blocks = (faces + RVX_BLOCK_SIZE - 1) / RVX_BLOCK_SIZE;
    const auto& caps = programs->device->GetCapabilities();
    if (faces > std::numeric_limits<uint32>::max() / 3u || leaves > faces ||
        faces > leaves * 128u || vg.pageCount > leaves ||
        groups > caps.maxComputeWorkGroupCount || blocks > caps.maxComputeWorkGroupCount ||
        blocks > caps.indexedIndirectExecution.maxDrawCount)
        return false;

    // Index and visibility outputs fit within their respective input sizes.
    // Commands occupy at most 20 bytes per 256-face block.
    if (programs->device->GetBackendType() == RHIBackendType::Vulkan &&
        (vg.leaves.size > RVX_STORAGE_RANGE || vg.triangles.size > RVX_STORAGE_RANGE))
        return false;

    // ImportBuffer creates distinct graph entries even for the same physical
    // resource. Allow only one selected packet in this graph definition.
    for (size_t i = 0; i < graph.GetRecordedPassCount(); ++i)
    {
        const auto name = graph.GetRecordedPassName(i);
        if (name == RVX_CULL_PASS || name == RVX_COMPACT_PASS)
            return false;
    }

    CullConstants constants;
    if (!SetCullTransform(world, viewProjection, constants))
        return false;

    // Finish all fallible admission work before either AddPass. Graph
    // definition allocation exceptions must abort the whole recording.
    auto recording = std::make_shared<VirtualGeometryRecording>();
    const auto leafInput = graph.ImportBuffer(RHIBufferRef(source.leaves), source.leavesAccess,
        {"VirtualGeometryLeaves", RGImportedResourceClass::Persistent});
    const auto triangleInput = graph.ImportBuffer(RHIBufferRef(source.triangles), source.trianglesAccess,
        {"VirtualGeometryTriangles", RGImportedResourceClass::Persistent});
    VirtualGeometryRasterOutput candidate;
    candidate.visibility = CreateWords(graph, leaves * sizeof(uint32),
        RHIBufferUsage::ShaderResource, "VirtualGeometryVisibility");
    candidate.indices = CreateWords(graph, faces * 3u * sizeof(uint32),
        RHIBufferUsage::Index, "VirtualGeometryIndices");
    candidate.arguments = CreateWords(graph, blocks * RVX_COMMAND_BYTES,
        RHIBufferUsage::IndirectArgs, "VirtualGeometryArguments");
    if (!leafInput.IsValid() || !triangleInput.IsValid() || !candidate.visibility.IsValid() ||
        !candidate.indices.IsValid() || !candidate.arguments.IsValid())
        return false;
    graph.SetExportAccess(leafInput, source.leavesAccess.uniformAccess);
    graph.SetExportAccess(triangleInput, source.trianglesAccess.uniformAccess);

    const auto write = MakeRGAccessDesc(RHIResourceState::UnorderedAccess,
                                        RHIShaderStage::Compute, RHIDiscardIntent::Discard);
    constexpr auto type = RenderGraphPassType::Compute;
    constexpr auto queue = RenderGraphQueueAffinity::Graphics;
    struct CullData
    {
        RGBufferHandle leaves;
        RGBufferHandle visibility;
    };
    graph.AddPass<CullData>(RVX_CULL_PASS, type, queue,
        [leafInput, visibility = candidate.visibility, write](RenderGraphBuilder& builder, CullData& data)
        {
            data.leaves = builder.Read(leafInput, RHIResourceState::ShaderResource, RHIShaderStage::Compute);
            data.visibility = builder.Write(visibility, write);
        },
        [programs, recording, constants, count = static_cast<uint32>(groups)](
            const CullData& data, RenderGraphPassContext& context)
        {
            recording->compacted.store(false, std::memory_order_release);
            recording->culled.store(false, std::memory_order_release);
            auto& device = *programs->device;
            auto* input = context.GetBuffer(data.leaves);
            auto* visibility = context.GetBuffer(data.visibility);
            const auto range = context.UploadConstants(device, &constants, sizeof(constants), "VirtualGeometryCull");
            if (!input || !visibility || !range)
            {
                context.MarkExecutionFailed("Virtual geometry cull inputs unavailable");
                return;
            }
            RHIDescriptorSetDesc set;
            set.SetLayout(programs->cull.bindings.Get())
                .BindBuffer(0, range.buffer, range.offset, range.size)
                .BindBuffer(1, input).BindBuffer(2, visibility);
            if (!programs->cull.Dispatch(device, context, set, count))
            {
                context.MarkExecutionFailed("Virtual geometry cull descriptor or retention failed");
                return;
            }
            recording->culled.store(true, std::memory_order_release);
        });

    struct CompactData
    {
        RGBufferHandle triangles;
        RGBufferHandle visibility;
        RGBufferHandle indices;
        RGBufferHandle arguments;
    };
    graph.AddPass<CompactData>(RVX_COMPACT_PASS, type, queue,
        [triangleInput, visibility = candidate.visibility, indices = candidate.indices,
         arguments = candidate.arguments, write](RenderGraphBuilder& builder, CompactData& data)
        {
            data.triangles = builder.Read(triangleInput, RHIResourceState::ShaderResource, RHIShaderStage::Compute);
            data.visibility = builder.Read(visibility, RHIResourceState::ShaderResource, RHIShaderStage::Compute);
            data.indices = builder.Write(indices, write);
            data.arguments = builder.Write(arguments, write);
        },
        [programs, recording, visibilityBytes = leaves * sizeof(uint32),
         count = static_cast<uint32>(blocks)](
            const CompactData& data, RenderGraphPassContext& context)
        {
            auto* input = context.GetBuffer(data.triangles);
            auto* visibility = context.GetBuffer(data.visibility);
            auto* indices = context.GetBuffer(data.indices);
            auto* arguments = context.GetBuffer(data.arguments);
            if (!recording->culled.load(std::memory_order_acquire) ||
                !input || !visibility || visibility->GetSize() != visibilityBytes ||
                !indices || !arguments)
            {
                context.MarkExecutionFailed("Virtual geometry compaction inputs unavailable");
                return;
            }
            RHIDescriptorSetDesc set;
            set.SetLayout(programs->compact.bindings.Get())
                .BindBuffer(3, input).BindBuffer(4, visibility, 0, visibilityBytes)
                .BindBuffer(5, indices).BindBuffer(6, arguments);
            if (!programs->compact.Dispatch(*programs->device, context, set, count))
            {
                context.MarkExecutionFailed("Virtual geometry compaction descriptor or retention failed");
                return;
            }
            recording->compacted.store(true, std::memory_order_release);
        });

    candidate.blockCount = static_cast<uint32>(blocks);
    candidate.triangleCount = static_cast<uint32>(faces);
    candidate.leafCount = static_cast<uint32>(leaves);
    candidate.m_recording = std::move(recording);
    out = std::move(candidate);
    return true;
}
}
