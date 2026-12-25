#pragma once

#include "RHI/RHICommandContext.h"
#include "RHI/RHIDevice.h"
#include "RayTracing/ResidentProbePasses.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <utility>
#include <vector>

namespace RVX::RoomCamera
{
    // The qualification runner pins the fixture and cooked shader hashes.
    // This owner creates the private probe pipeline and the opaque transport
    // scene once. Camera rendering continues to use the sample's own scene.
    struct RoomKernels
    {
        ResidentProbeKernels kernels;
        RHIAccelerationStructureRef blas;
        RHIAccelerationStructureRef tlas;

        [[nodiscard]] bool Initialize(IRHIDevice& device, const std::filesystem::path& dxil,
                                      const std::filesystem::path& fixture, bool partition)
        {
            const auto& capabilities = device.GetCapabilities();
            if (tlas || blas || device.GetBackendType() != RHIBackendType::DX12 ||
                !capabilities.supportsRaytracing || !capabilities.supportsRaytracingPipeline ||
                device.QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
            {
                return false;
            }

            RoomKernels pending;
            std::vector<Position> vertices;
            if (!ReadVertices(fixture, vertices))
                return false;
            if (partition)
            {
                // Black, two-sided transport divider. The Hero raster view
                // remains unchanged so both sides of the ceiling are visible.
                constexpr float32 x = 1.07742f;
                constexpr Position a{x, 0, -3.64f}, b{x, 2.89f, -3.64f};
                constexpr Position c{x, 2.89f, 0}, d{x, 0, 0};
                vertices.insert(vertices.end(), {a,b,c,a,c,d});
            }
            if (!CreatePipelines(device, dxil, pending.kernels) ||
                !BuildScene(device, vertices, pending.blas, pending.tlas))
            {
                return false;
            }
            *this = std::move(pending);
            return true;
        }

    private:
        using Position = std::array<float32, 3>;
        static_assert(sizeof(Position) == 12 && std::endian::native == std::endian::little);

        static bool ReadVertices(const std::filesystem::path& fixture, std::vector<Position>& vertices)
        {
            // G2R1 has a 16-byte header, 386,199 plain vertices, and 30
            // records with three scalar values and 17 x 17 reference samples.
            constexpr std::array<uint32, 4> header{0x31523247u, 386199u, 30u, 17u * 17u};
            constexpr auto vertexBytes = header[1] * sizeof(Position);
            constexpr auto fileBytes = sizeof(header) + vertexBytes +
                                       header[2] * (3 + header[3]) * sizeof(float32);
            std::ifstream input(fixture, std::ios::binary | std::ios::ate);
            if (!input || input.tellg() != static_cast<std::streamoff>(fileBytes))
                return false;

            input.seekg(0);
            std::array<uint32, 4> actual{};
            if (!input.read(reinterpret_cast<char*>(actual.data()), sizeof(actual)) || actual != header)
                return false;
            vertices.resize(header[1]);
            if (!input.read(reinterpret_cast<char*>(vertices.data()), vertexBytes))
                return false;
            return std::ranges::all_of(vertices, [](const Position& position)
            {
                return std::ranges::all_of(position, [](float32 component)
                {
                    return std::isfinite(component);
                });
            });
        }

        static RHIShaderRef LoadShader(IRHIDevice& device, const std::filesystem::path& directory,
                                       const char* entry, RHIShaderStage stage)
        {
            const auto path = directory / std::filesystem::path(entry).concat(".dxil");
            std::ifstream input(path, std::ios::binary | std::ios::ate);
            constexpr std::streamoff RVX_DXIL_MAX_BYTES = 4 * 1024 * 1024;
            const std::streamoff length = input.tellg();
            if (length < 32 || length > RVX_DXIL_MAX_BYTES)
                return {};

            std::vector<char> bytes(static_cast<size_t>(length));
            input.seekg(0);
            constexpr std::array magic{'D', 'X', 'B', 'C'};
            if (!input.read(bytes.data(), length) || !std::equal(magic.begin(), magic.end(), bytes.begin()))
                return {};

            return device.CreateShader({
                .stage = stage,
                .bytecode = bytes.data(),
                .bytecodeSize = static_cast<uint64>(bytes.size()),
                .entryPoint = entry,
                .debugName = entry,
            });
        }

        static bool CreatePipelines(IRHIDevice& device, const std::filesystem::path& dxil,
                                    ResidentProbeKernels& output)
        {
            const auto rayGen = LoadShader(device, dxil, "ProbeRayGen", RHIShaderStage::RayGeneration);
            const auto miss = LoadShader(device, dxil, "ProbeMiss", RHIShaderStage::Miss);
            const auto hit = LoadShader(device, dxil, "ProbeClosestHit", RHIShaderStage::ClosestHit);
            if (!rayGen || !miss || !hit)
                return false;

            RHIDescriptorSetLayoutDesc traceLayout;
            traceLayout.AddBinding(0, RHIBindingType::AccelerationStructure, RHIShaderStage::AllRayTracing);
            traceLayout.AddBinding(1, RHIBindingType::StorageBuffer, RHIShaderStage::AllRayTracing);
            traceLayout.AddBinding(2, RHIBindingType::UniformBuffer, RHIShaderStage::AllRayTracing);
            traceLayout.AddBinding(3, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing);
            output.traceLayout = device.CreateDescriptorSetLayout(traceLayout);

            RHIDescriptorSetLayoutDesc computeLayout;
            computeLayout.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
            computeLayout.AddBinding(1, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
            computeLayout.AddBinding(2, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
            computeLayout.AddBinding(3, RHIBindingType::UniformBuffer, RHIShaderStage::Compute);
            output.computeLayout = device.CreateDescriptorSetLayout(computeLayout);
            if (!output.traceLayout || !output.computeLayout)
                return false;

            RHIPipelineLayoutDesc traceRoot;
            traceRoot.setLayouts = {output.traceLayout.Get()};
            output.tracePipelineLayout = device.CreatePipelineLayout(traceRoot);
            RHIPipelineLayoutDesc computeRoot;
            computeRoot.setLayouts = {output.computeLayout.Get()};
            output.computePipelineLayout = device.CreatePipelineLayout(computeRoot);
            if (!output.tracePipelineLayout || !output.computePipelineLayout)
                return false;

            RHIRayTracingShaderGroupDesc generationGroup;
            generationGroup.type = RHIRayTracingShaderGroupType::General;
            generationGroup.exportName = "ProbeRayGen";
            generationGroup.generalShader = rayGen.Get();
            RHIRayTracingShaderGroupDesc missGroup;
            missGroup.type = RHIRayTracingShaderGroupType::General;
            missGroup.exportName = "ProbeMiss";
            missGroup.generalShader = miss.Get();
            RHIRayTracingShaderGroupDesc hitGroup;
            hitGroup.type = RHIRayTracingShaderGroupType::TrianglesHitGroup;
            hitGroup.exportName = "ProbeHitGroup";
            hitGroup.closestHitShader = hit.Get();

            RHIRayTracingPipelineDesc trace;
            trace.pipelineLayout = output.tracePipelineLayout.Get();
            trace.shaderGroups = {generationGroup, missGroup, hitGroup};
            trace.maxRecursionDepth = 1;
            trace.maxPayloadSize = 16;
            trace.maxAttributeSize = 8;
            output.trace = device.CreateRayTracingPipeline(trace);
            if (!output.trace)
                return false;

            RHIShaderTableDesc table;
            table.rayTracingPipelineOwner = output.trace;
            table.rayGenerationRecords.push_back(RHIShaderTableRecord{0});
            table.missRecords.push_back(RHIShaderTableRecord{1});
            table.hitGroupRecords.push_back(RHIShaderTableRecord{2});
            output.table = device.CreateShaderTable(table);
            if (!output.table)
                return false;

            const auto makeCompute = [&](const char* entry) -> RHIPipelineRef
            {
                const auto shader = LoadShader(device, dxil, entry, RHIShaderStage::Compute);
                return shader ? device.CreateComputePipeline({shader.Get(), output.computePipelineLayout.Get(), entry})
                              : RHIPipelineRef{};
            };
            output.plan = makeCompute("PlanProbeSites");
            output.reduce = makeCompute("ReduceProbeSites");
            output.resolve = makeCompute("ResolveProbeSites");
            output.compact = makeCompute("CompactProbeSites");
            output.scatter = makeCompute("ScatterProbeSites");
            return output.plan && output.reduce && output.resolve && output.compact && output.scatter;
        }

        static bool BuildScene(IRHIDevice& device, const std::vector<Position>& vertices,
                               RHIAccelerationStructureRef& blas, RHIAccelerationStructureRef& tlas)
        {
            RHIBufferDesc vertexDesc;
            vertexDesc.size = vertices.size() * sizeof(Position);
            vertexDesc.stride = sizeof(Position);
            vertexDesc.memoryType = RHIMemoryType::Upload;
            vertexDesc.usage = RHIBufferUsage::Vertex | RHIBufferUsage::AccelerationStructureInput |
                               RHIBufferUsage::DeviceAddress;
            vertexDesc.debugName = "RoomProbeVertices";
            const auto vertexBuffer = device.CreateBuffer(vertexDesc);
            if (!vertexBuffer || !vertexBuffer->Upload(vertices.data(), vertices.size()))
                return false;

            RHIRayTracingGeometryDesc geometry;
            geometry.flags = RHIRayTracingGeometryFlags::Opaque;
            geometry.triangles.vertexBuffer = vertexBuffer.Get();
            geometry.triangles.vertexStride = sizeof(Position);
            geometry.triangles.vertexFormat = RHIFormat::RGB32_FLOAT;
            geometry.triangles.vertexCount = static_cast<uint32>(vertices.size());
            RHIBottomLevelASDesc bottom;
            bottom.geometries = {geometry};
            const auto bottomSize = device.GetBottomLevelASBuildSizes(bottom);
            if (!bottomSize.IsValid())
                return false;

            blas = device.CreateAccelerationStructure({
                .type = RHIAccelerationStructureType::BottomLevel,
                .size = bottomSize.accelerationStructureSize,
                .debugName = "RoomProbeBLAS",
            });
            if (!blas || !blas->GetStorageBuffer() || !blas->GetGPUVirtualAddress())
                return false;

            RHIRayTracingInstanceDesc instance;
            instance.bottomLevel = blas.Get();
            instance.flags = RHIRayTracingInstanceFlags::TriangleCullDisable;
            const auto instanceRecord = PackRHIRayTracingInstanceRecord(instance, blas->GetGPUVirtualAddress());
            RHIBufferDesc instanceDesc;
            instanceDesc.size = sizeof(instanceRecord);
            instanceDesc.stride = sizeof(instanceRecord);
            instanceDesc.memoryType = RHIMemoryType::Upload;
            instanceDesc.usage = RHIBufferUsage::ShaderResource | RHIBufferUsage::AccelerationStructureInput |
                                 RHIBufferUsage::DeviceAddress;
            instanceDesc.debugName = "RoomProbeInstance";
            const auto instanceBuffer = device.CreateBuffer(instanceDesc);
            if (!instanceBuffer || !instanceBuffer->Upload(&instanceRecord, 1))
                return false;

            RHITopLevelASDesc top;
            top.instanceBuffer = instanceBuffer.Get();
            top.instanceCount = 1;
            const auto topSize = device.GetTopLevelASBuildSizes(top);
            if (!topSize.IsValid())
                return false;
            tlas = device.CreateAccelerationStructure({
                .type = RHIAccelerationStructureType::TopLevel,
                .size = topSize.accelerationStructureSize,
                .debugName = "RoomProbeTLAS",
            });
            if (!tlas || !tlas->GetStorageBuffer() || !tlas->GetGPUVirtualAddress())
                return false;

            RHIBufferDesc scratchDesc;
            scratchDesc.size = bottomSize.buildScratchSize;
            scratchDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::DeviceAddress;
            scratchDesc.debugName = "RoomProbeBLASScratch";
            const auto bottomScratch = device.CreateBuffer(scratchDesc);
            scratchDesc.size = topSize.buildScratchSize;
            scratchDesc.debugName = "RoomProbeTLASScratch";
            const auto topScratch = device.CreateBuffer(scratchDesc);
            const auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
            const auto fence = device.CreateFence(0);
            if (!commands || !fence || !bottomScratch || !topScratch)
                return false;

            commands->Begin();
            commands->BufferBarrier(bottomScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
            commands->BuildBottomLevelAccelerationStructure(blas.Get(), bottom, bottomScratch.Get());
            commands->BufferBarrier(topScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
            commands->BuildTopLevelAccelerationStructure(tlas.Get(), top, topScratch.Get());
            commands->End();
            const auto completion = device.SubmitCommandContext(commands.Get(), fence.Get());
            if (completion)
                device.WaitForFence(fence.Get(), completion);
            if (!completion || fence->GetCompletedValue() < completion)
            {
                // The backend can submit commands before signaling fails.
                // Drain while the command list and all build inputs are alive.
                if (device.QueryRuntimeStatus() == RHIDeviceRuntimeStatus::Ready)
                    device.WaitIdle();
                return false;
            }
            return device.QueryRuntimeStatus() == RHIDeviceRuntimeStatus::Ready;
        }
    };
}
