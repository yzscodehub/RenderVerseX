#pragma once

#include "Common/RenderGraphValidationAccess.h"
#include "RHI/RHIIndirectExecution.h"

#include <algorithm>
#include <array>
#include <span>

namespace RVX::Test::VirtualGeometryNative
{
    // A leaf may contain triangles arbitrarily far apart in the source order.
    // Gather its visibility using the inverse permutation, then compact each
    // 256-triangle block in source order. Equal D32 values must retain the
    // same winning primitive as the direct draw, including across instances.
    inline constexpr uint32 RVX_TRIANGLES_PER_BLOCK = 256;

    inline constexpr const char* StableShader = R"(
        groupshared uint prefix[256];

        uint Scan(uint lane, uint enabled)
        {
            prefix[lane] = enabled;
            GroupMemoryBarrierWithGroupSync();
            [unroll]
            for (uint step = 1; step < 256; step *= 2)
            {
                uint value = prefix[lane];
                if (lane >= step)
                    value += prefix[lane - step];
                GroupMemoryBarrierWithGroupSync();
                prefix[lane] = value;
                GroupMemoryBarrierWithGroupSync();
            }
            return prefix[lane] - enabled;
        }

        StructuredBuffer<uint> Visibility : register(t0);
        RWStructuredBuffer<uint> Commands : register(u1);

        void Emit(uint slot, uint count, uint start, uint instances)
        {
            uint offset = 5u * slot;
            Commands[offset] = count;
            Commands[offset + 1u] = instances;
            Commands[offset + 2u] = start;
            Commands[offset + 3u] = 0u;
            Commands[offset + 4u] = 0u;
        }

    #if RVX_MERGE
        // A single workgroup scans the much shorter command list. All lanes
        // advance by the same number of slots after each 256-command chunk.
        [numthreads(256, 1, 1)]
        void CSMain(uint lane : SV_GroupIndex)
        {
            uint words, stride;
            Visibility.GetDimensions(words, stride);
            uint blocks = words / 5u;
            uint offset = 0u;
            for (uint base = 0; base < blocks; base += 256u)
            {
                uint slot = base + lane;
                uint count = 0u;
                if (slot < blocks)
                    count = Visibility[slot * 5u];
                uint destination = offset + Scan(lane, count != 0u ? 1u : 0u);
                offset += prefix[255];
                if (count != 0u)
                    Emit(destination + 1u, count, slot * 768u, 1u);
                GroupMemoryBarrierWithGroupSync();
            }
            if (lane == 0u)
                Emit(0u, offset, 0u, 0u);
            for (uint unused = offset + lane; unused < blocks; unused += 256u)
                Emit(unused + 1u, 0u, 0u, 0u);
        }
    #else
        StructuredBuffer<uint4> Sources : register(t2); // xyz = original triangle, w = leaf
        RWStructuredBuffer<uint> Indices : register(u3);

        [numthreads(256, 1, 1)]
        void CSMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
        {
            uint triangles, stride;
            Sources.GetDimensions(triangles, stride);
            uint base = group.x * 256u;
            uint4 source = 0u;
            uint enabled = 0u;
            if (base + lane < triangles)
            {
                source = Sources[base + lane];
                enabled = Visibility[5u * source.w] != 0u ? 1u : 0u;
            }
            uint destination = Scan(lane, enabled);
            uint count = prefix[255];
            if (lane == 0u)
                Emit(group.x, 3u * count, 3u * base, 1u);
            if (enabled != 0u)
            {
                uint index = 3u * (base + destination);
                Indices[index] = source.x;
                Indices[index + 1u] = source.y;
                Indices[index + 2u] = source.z;
            }
            if (lane >= count && base + lane < triangles)
            {
                uint index = 3u * (base + lane);
                Indices[index] = 0u;
                Indices[index + 1u] = 0u;
                Indices[index + 2u] = 0u;
            }
        }
    #endif
    )";

    struct StableProgram
    {
        RHIDescriptorSetLayoutRef bindings;
        RHIPipelineLayoutRef layout;
        RHIPipelineRef pipeline;

        bool Init(IRHIDevice& device, RHIShader* shader, bool merge)
        {
            if (!shader)
                return false;
            RHIDescriptorSetLayoutDesc desc;
            desc.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
            desc.AddBinding(1, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
            if (!merge)
            {
                desc.AddBinding(2, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
                desc.AddBinding(3, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
            }
            bindings = device.CreateDescriptorSetLayout(desc);
            if (!bindings)
                return false;
            RHIPipelineLayoutDesc layoutDesc;
            layoutDesc.setLayouts = {bindings.Get()};
            layout = device.CreatePipelineLayout(layoutDesc);
            if (!layout)
                return false;
            RHIComputePipelineDesc compute;
            compute.computeShader = shader;
            compute.pipelineLayout = layout.Get();
            compute.debugName = merge ? "StableCommandScan" : "StableTriangleScan";
            pipeline = device.CreateComputePipeline(compute);
            return pipeline.Get() != nullptr;
        }

        void Add(RenderGraph& graph, IRHIDevice& device, uint32 groups, RGBufferHandle input,
                 RGBufferHandle output, RGBufferHandle sources = {}, RGBufferHandle indices = {}) const
        {
            const bool merge = !sources.IsValid();
            struct ScanBuffers
            {
                std::array<RGBufferHandle, 4> handles{};
            };
            graph.AddPass<ScanBuffers>(merge ? "StableCommandScan" : "StableTriangleScan", RenderGraphPassType::Compute,
                [&](RenderGraphBuilder& builder, ScanBuffers& data)
                {
                    const auto write = MakeRGAccessDesc(RHIResourceState::UnorderedAccess, RHIShaderStage::Compute,
                                                         RHIDiscardIntent::Discard);
                    data.handles[0] = builder.Read(input, RHIResourceState::ShaderResource, RHIShaderStage::Compute);
                    data.handles[1] = builder.Write(output, write);
                    if (!merge)
                    {
                        data.handles[2] = builder.Read(sources, RHIResourceState::ShaderResource, RHIShaderStage::Compute);
                        data.handles[3] = builder.Write(indices, write);
                    }
                },
                [this, &device, groups, merge](const ScanBuffers& data, RenderGraphPassContext& pass)
                {
                    RHIDescriptorSetDesc desc;
                    desc.SetLayout(bindings.Get());
                    for (uint32 i = 0; i < (merge ? 2u : 4u); ++i)
                    {
                        auto* buffer = pass.GetBuffer(data.handles[i]);
                        if (!buffer)
                        {
                            pass.MarkExecutionFailed("Stable geometry input missing");
                            return;
                        }
                        desc.BindBuffer(i, buffer);
                    }
                    const auto set = device.CreateDescriptorSet(desc);
                    if (!set || !set->IsReadyForBinding(bindings.Get()) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(set)))
                    {
                        pass.MarkExecutionFailed("Stable geometry descriptors unavailable");
                        return;
                    }
                    auto& commands = pass.Commands();
                    commands.SetPipeline(pipeline.Get());
                    commands.SetDescriptorSet(0, set.Get());
                    commands.Dispatch(groups, 1, 1);
                });
        }
    };

    inline void AddStableReadback(RenderGraph& graph, const char* name, RGBufferHandle src,
                                  const RHIBufferRef& buffer, uint64 bytes)
    {
        const auto dst = graph.ImportBuffer(buffer, RHIResourceState::CopyDest);
        struct Copy { RGBufferHandle src; RGBufferHandle dst; };
        graph.AddPass<Copy>(name, RenderGraphPassType::Copy,
            [&](RenderGraphBuilder& builder, Copy& data)
            {
                data.src = builder.Read(src, RHIResourceState::CopySource);
                data.dst = builder.Write(dst, RHIResourceState::CopyDest);
                builder.SetExportState(dst, RHIResourceState::CopyDest);
            },
            [bytes](const Copy& data, RenderGraphPassContext& pass)
            {
                auto* source = pass.GetBuffer(data.src);
                auto* destination = pass.GetBuffer(data.dst);
                if (!source || !destination)
                {
                    pass.MarkExecutionFailed("Missing geometry readback");
                    return;
                }
                pass.Commands().CopyBuffer(source, destination, 0, 0, bytes);
            });
    }

    // Compare the actual indirect payload, including the initialized tail.
    // Do not sort the GPU output. Its ordering is part of the contract.
    inline bool CheckStableDraws(std::span<const uint32> original, std::span<const uint32> leafIds,
                                  std::span<const IndirectDrawIndexedCommand> visibility,
                                  std::span<const uint32> indices,
                                  std::span<const IndirectDrawIndexedCommand> draws, bool compact)
    {
        size_t slot = compact ? 1 : 0;
        for (size_t base = 0; base < leafIds.size(); base += RVX_TRIANGLES_PER_BLOCK)
        {
            const size_t end = std::min(base + RVX_TRIANGLES_PER_BLOCK, leafIds.size());
            size_t output = base*3;
            for (size_t i = base; i < end; ++i)
            {
                if (!visibility[leafIds[i]].indexCount)
                    continue;
                for (size_t corner = 0; corner < 3; ++corner)
                    if (indices[output++] != original[i*3 + corner])
                        return false;
            }
            const size_t count = output - base*3;
            for (; output < end*3; ++output)
                if (indices[output] != 0)
                    return false;
            if (compact && count == 0)
                continue;
            if (slot >= draws.size())
                return false;
            const auto& draw = draws[slot++];
            if (draw.indexCount != count || draw.firstIndex != base*3 || draw.instanceCount != 1 ||
                draw.vertexOffset || draw.firstInstance)
                return false;
        }
        if (!compact)
            return slot == draws.size();
        if (draws[0].indexCount != slot-1 || draws[0].firstIndex || draws[0].instanceCount ||
            draws[0].vertexOffset || draws[0].firstInstance)
            return false;
        for (; slot < draws.size(); ++slot)
        {
            const auto& draw = draws[slot];
            if (draw.indexCount || draw.firstIndex || draw.instanceCount || draw.vertexOffset || draw.firstInstance)
                return false;
        }
        return true;
    }
}
