#pragma once

#include "Common/GpuTestUtils.h"
#include "Common/RenderGraphValidationAccess.h"
#include "Common/RenderRuntimeTestHarness.h"
#include "Core/Hash/SHA256.h"
#include "Render/Context/RenderContext.h"
#include "Render/RayTracing/RayTracingScene.h"
#include "Render/RayTracing/RayTracingSceneManager.h"
#include "Render/Renderer/RenderScene.h"
#include "Resource/Cooked/CookedMeshArtifactReader.h"
#include "Resource/Types/MaterialResource.h"
#include "Resource/Types/MeshResource.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <locale>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace RVX::Test::RockProxy
{
    struct Instance
    {
        uint32 meshIndex = 0;
        uint32 material = 0;
        std::array<float, 12> transform{};
    };

    struct Ray
    {
        std::array<float, 3> origin{};
        float tMin = 0.0f;
        std::array<float, 3> direction{};
        float tMax = 0.0f;
    };
    static_assert(sizeof(Ray) == 32 && offsetof(Ray, direction) == 16 && offsetof(Ray, tMax) == 28);

    namespace Detail
    {
        namespace fs = std::filesystem;

        constexpr uint32 RVX_INVALID_HIT = (std::numeric_limits<uint32>::max)();
        constexpr uint32 RVX_RESULT_MARKER = 0x52565852u;
        constexpr std::array<uint32, 2> RVX_MESH_IDS{211, 212};
        constexpr std::array<uint32, 2> RVX_MATERIAL_IDS{11, 12};
        constexpr std::array<size_t, 2> RVX_VERTEX_COUNTS{80238, 11106};
        constexpr std::array<size_t, 2> RVX_TRIANGLE_COUNTS{153472, 20174};

        inline void Require(bool condition, const char* message)
        {
            if (!condition)
                throw std::runtime_error(message);
        }

        inline bool IsFinite(std::span<const float> values)
        {
            return std::all_of(values.begin(), values.end(), [](float value) { return std::isfinite(value); });
        }

        inline size_t RockIndex(uint32 meshIndex)
        {
            Require(meshIndex == RVX_MESH_IDS[0] || meshIndex == RVX_MESH_IDS[1], "Unexpected rock mesh");
            return meshIndex == RVX_MESH_IDS[0] ? 0u : 1u;
        }

        inline Mat4 WorldMatrix(const Instance& instance)
        {
            Mat4 matrix(1.0f);
            for (int row = 0; row < 3; ++row)
                for (int column = 0; column < 4; ++column)
                    matrix[column][row] = instance.transform[row * 4 + column];
            return matrix;
        }

        inline void Validate(std::span<const Resource::CookedMeshRecord> meshes,
                             std::span<const Instance> instances, std::span<const Ray> rays,
                             std::span<const uint32> cutIds, const fs::path& output)
        {
            Require(meshes.size() == 395 && instances.size() == 24, "Unexpected Gorge asset or instance count");
            Require(!output.empty() && fs::symlink_status(output).type() == fs::file_type::not_found,
                    "Expected a fresh rock proxy output directory");
            Require(cutIds.size() >= 3 && cutIds.size() <= 64 &&
                    std::unordered_set<uint32>(cutIds.begin(), cutIds.end()).size() == cutIds.size(),
                    "Expected distinct cut identities");
            Require(rays.size() >= 4 && rays.size() <= 4096, "Unexpected rock proxy ray count");
            std::array<size_t, 2> counts{};
            for (const auto& instance : instances)
            {
                const size_t rock = RockIndex(instance.meshIndex);
                const float determinant = glm::determinant(Mat3(WorldMatrix(instance)));
                Require(instance.material == RVX_MATERIAL_IDS[rock] && IsFinite(instance.transform) &&
                        std::isfinite(determinant) && determinant > 1.e-12f,
                        "Invalid rock material or affine transform");
                ++counts[rock];
            }
            Require(counts == std::array<size_t, 2>{9, 15}, "Rock instance inventory changed");
            for (const Ray& ray : rays)
            {
                const Vec3 direction(ray.direction[0], ray.direction[1], ray.direction[2]);
                Require(IsFinite(ray.origin) && IsFinite(ray.direction) &&
                        std::abs(glm::dot(direction, direction) - 1.0f) < 1.e-5f &&
                        std::isfinite(ray.tMin) && std::isfinite(ray.tMax) &&
                        ray.tMin > 0.0f && ray.tMax > ray.tMin && ray.tMax <= 1.e6f,
                        "Invalid finite segment");
            }
            for (size_t i = 0; i < RVX_MESH_IDS.size(); ++i)
            {
                const auto& lod = meshes[RVX_MESH_IDS[i]].lodMeshes;
                Require(lod.size() == 1 && lod.front() && lod.front()->GetVertexCount() == RVX_VERTEX_COUNTS[i] &&
                        lod.front()->GetIndexCount() == 3 * RVX_TRIANGLE_COUNTS[i], "Rock geometry changed");
                const auto& sections = lod.front()->GetSubMeshes();
                Require(sections.size() == 1 && sections.front().indexOffset == 0 &&
                        sections.front().baseVertex == 0 && sections.front().indexCount == lod.front()->GetIndexCount() &&
                        sections.front().materialId == RVX_MATERIAL_IDS[i], "Rock section or source material changed");
            }
        }

        struct RegisteredRocks
        {
            RenderRuntimeTestHarness resources;
            std::array<Resource::MeshResource, 2> meshes;
            std::array<Resource::MaterialResource, 2> materials;
            RenderScene scene;
            RayTracingSceneManager manager;

            void Initialize(IRHIDevice& device, std::span<const Resource::CookedMeshRecord> cooked,
                            std::span<const Instance> instances)
            {
                Require(resources.Initialize(&device), "Rock registry creation failed");
                for (size_t i = 0; i < meshes.size(); ++i)
                {
                    auto& mesh = meshes[i];
                    mesh.SetId(RVX_MESH_IDS[i]);
                    mesh.SetName("GorgeRockProxyGeometry");
                    mesh.SetMesh(cooked[RVX_MESH_IDS[i]].lodMeshes.front());
                    auto& material = materials[i];
                    material.SetId(RVX_MATERIAL_IDS[i]);
                    material.SetName("GorgeRockProxyMaterial");
                    auto opaque = std::make_shared<Material>("GorgeRockProxyMaterial");
                    Require(material.SetMaterialData(std::move(opaque)) && resources.UploadImmediate(&mesh) &&
                            resources.UploadImmediate(&material) && resources.IsGPUReady(mesh.GetId()) &&
                            resources.IsGPUReady(material.GetId()), "Rock resource admission failed");
                }
                for (size_t i = 0; i < instances.size(); ++i)
                {
                    const auto& instance = instances[i];
                    const size_t slot = RockIndex(instance.meshIndex);
                    RenderObject object;
                    object.entityId = i + 1;
                    object.mesh = resources.GetHandle(meshes[slot].GetId());
                    object.material = resources.GetHandle(materials[slot].GetId());
                    object.worldMatrix = WorldMatrix(instance);
                    object.normalMatrix = glm::transpose(glm::inverse(object.worldMatrix));
                    object.drawable = true;
                    object.materialModes = {RenderMaterialMode::Opaque};
                    Require(object.mesh.IsValid() && object.material.IsValid(), "Invalid rock resource generation");
                    scene.AddObject(object);
                }
                manager.Initialize(&device);
                manager.SetBLASCompactionEnabled(false);
                Require(manager.IsSupported(), "Hardware acceleration structures unavailable");
            }
        };

        struct Hit
        {
            float distance = 0.0f;
            uint32 instance = 0;
            uint32 primitive = 0;
            uint32 valid = 0;
            bool operator==(const Hit&) const = default;
        };

        struct ShaderResult
        {
            Hit hit;
            uint32 cut = 0;
            uint32 ray = 0;
            uint32 marker = 0;
            uint32 reserved = 0;
        };
        static_assert(sizeof(ShaderResult) == 32);

        struct TraceProgram
        {
            RHIDescriptorSetLayoutRef setLayout;
            RHIPipelineLayoutRef pipelineLayout;
            RHIPipelineRef pipeline;
            RHIShaderTableRef table;
        };

        inline TraceProgram Compile(IRHIDevice& device, RHIBackendType backend,
                                    const std::string& path, const std::string& source)
        {
            auto compiler = CreateShaderCompiler();
            Require(compiler != nullptr, "Rock proxy shader compiler unavailable");
            const auto compile = [&](RHIShaderStage stage, const char* entry)
            {
                ShaderCompileOptions options;
                options.stage = stage;
                options.entryPoint = entry;
                options.sourceCode = source.c_str();
                options.sourcePath = path.c_str();
                options.targetProfile = "lib_6_3";
                options.targetBackend = backend;
                const auto result = compiler->Compile(options);
                if (!result.success)
                    throw std::runtime_error(result.errorMessage);
                RHIShaderDesc desc;
                desc.stage = stage;
                desc.entryPoint = entry;
                desc.bytecode = result.bytecode.data();
                desc.bytecodeSize = result.bytecode.size();
                return device.CreateShader(desc);
            };
            const auto rayGen = compile(RHIShaderStage::RayGeneration, "TraceSegment");
            const auto miss = compile(RHIShaderStage::Miss, "RecordMiss");
            const auto closest = compile(RHIShaderStage::ClosestHit, "RecordHit");
            Require(rayGen && miss && closest, "Rock proxy shader creation failed");
            TraceProgram program;
            RHIDescriptorSetLayoutDesc bindings;
            bindings.AddBinding(0, RHIBindingType::AccelerationStructure, RHIShaderStage::AllRayTracing);
            bindings.AddBinding(1, RHIBindingType::StorageBuffer, RHIShaderStage::RayGeneration);
            bindings.AddBinding(2, RHIBindingType::UniformBuffer, RHIShaderStage::RayGeneration);
            bindings.AddBinding(3, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::RayGeneration);
            program.setLayout = device.CreateDescriptorSetLayout(bindings);
            Require(program.setLayout.Get() != nullptr, "Rock proxy descriptor layout creation failed");
            RHIPipelineLayoutDesc layout;
            layout.setLayouts = {program.setLayout.Get()};
            program.pipelineLayout = device.CreatePipelineLayout(layout);
            Require(program.pipelineLayout.Get() != nullptr, "Rock proxy pipeline layout creation failed");
            RHIRayTracingShaderGroupDesc rg, mg, hg;
            rg.type = RHIRayTracingShaderGroupType::General;
            rg.exportName = "TraceSegment";
            rg.generalShader = rayGen.Get();
            mg.type = RHIRayTracingShaderGroupType::General;
            mg.exportName = "RecordMiss";
            mg.generalShader = miss.Get();
            hg.type = RHIRayTracingShaderGroupType::TrianglesHitGroup;
            hg.exportName = "RockProxyHitGroup";
            hg.closestHitShader = closest.Get();
            RHIRayTracingPipelineDesc desc;
            desc.pipelineLayout = program.pipelineLayout.Get();
            desc.shaderGroups = {rg, mg, hg};
            desc.maxRecursionDepth = 1;
            desc.maxPayloadSize = sizeof(Hit);
            desc.maxAttributeSize = 8;
            program.pipeline = device.CreateRayTracingPipeline(desc);
            Require(program.pipeline.Get() != nullptr, "Rock proxy ray-tracing pipeline unavailable");
            RHIShaderTableDesc table;
            table.rayTracingPipelineOwner = program.pipeline;
            table.rayGenerationRecords.push_back(RHIShaderTableRecord{0});
            table.missRecords.push_back(RHIShaderTableRecord{1});
            table.hitGroupRecords.push_back(RHIShaderTableRecord{2});
            program.table = device.CreateShaderTable(table);
            Require(program.table.Get() != nullptr, "Rock proxy shader table creation failed");
            return program;
        }

        template<typename T>
        inline RHIBufferRef Upload(IRHIDevice& device, std::span<const T> values,
                                   RHIBufferUsage usage, const char* name)
        {
            RHIBufferDesc desc;
            desc.size = values.size_bytes();
            desc.stride = sizeof(T);
            desc.usage = usage;
            desc.memoryType = RHIMemoryType::Upload;
            desc.debugName = name;
            auto buffer = device.CreateBuffer(desc);
            Require(buffer.Get() != nullptr, "Rock proxy upload allocation failed");
            void* mapped = buffer->Map();
            Require(mapped != nullptr, "Rock proxy upload mapping failed");
            std::memcpy(mapped, values.data(), values.size_bytes());
            Require(buffer->CommitMappedWrite(), "Rock proxy upload failed");
            return buffer;
        }

        inline std::vector<RHIRayTracingInstanceRecord> SnapshotInstances(
            RayTracingSceneManager& manager, std::span<const Instance> instances)
        {
            auto* buffer = manager.GetInstanceBuffer();
            std::vector<RHIRayTracingInstanceRecord> records(instances.size());
            const size_t bytes = records.size() * sizeof(records[0]);
            Require(buffer && buffer->GetSize() >= bytes &&
                    manager.GetTopLevelBuildDesc().GetInstanceCount() == records.size(),
                    "Rock proxy instance buffer is incomplete");
            const void* mapped = buffer->Map();
            Require(mapped != nullptr, "Cannot inspect uploaded rock proxy instance records");
            std::memcpy(records.data(), mapped, bytes);
            buffer->Unmap();
            std::array<uint64, 2> addresses{};
            for (size_t i = 0; i < instances.size(); ++i)
            {
                const auto& record = records[i];
                const auto& source = instances[i];
                const size_t slot = RockIndex(source.meshIndex);
                if (addresses[slot] == 0)
                    addresses[slot] = record.accelerationStructureAddress;
                Require(std::equal(source.transform.begin(), source.transform.end(), record.transform) &&
                        record.instanceIdAndMask == (0xff000000u | static_cast<uint32>(i)) &&
                        record.accelerationStructureAddress == addresses[slot] && addresses[slot] != 0,
                        "Native rock proxy instance differs from the source");
            }
            Require(addresses[0] != addresses[1], "Rock proxy meshes share an unexpected BLAS address");
            return records;
        }

        inline std::vector<ShaderResult> Dispatch(
            RenderContext& context, const TraceProgram& program, RayTracingSceneManager& manager,
            const RayTracingSceneBuildPlan& plan, const RHIBufferRef& rays, uint32 rayCount, uint32 cut)
        {
            auto& device = *context.GetDevice();
            std::array<uint32, 64> constants{};
            constants[0] = cut;
            const auto uniform = Upload(device, std::span<const uint32>(constants),
                                        RHIBufferUsage::Constant, "RockProxyReplay");
            const uint64 bytes = uint64(rayCount) * sizeof(ShaderResult);
            RHIBufferDesc desc;
            desc.size = bytes;
            desc.usage = RHIBufferUsage::CopyDst;
            desc.memoryType = RHIMemoryType::Readback;
            desc.debugName = "RockProxyReadback";
            const auto readback = device.CreateBuffer(desc);
            Require(readback.Get() != nullptr, "Rock proxy readback allocation failed");
            const auto tlas = RHIAccelerationStructureRef(manager.GetTopLevelAS());
            Require(tlas && tlas->GetStorageBuffer() && manager.GetTopLevelScratchBuffer(),
                    "Rock proxy TLAS storage is missing");

            RenderGraph graph;
            RenderGraphValidationAccess::SetDevice(graph, &device);
            const auto tlasHandle = graph.ImportBuffer(RHIBufferRef(tlas->GetStorageBuffer()),
                MakeRHIBufferAccessSnapshot(RHIResourceState::AccelerationStructureRead, RHIShaderStage::AllRayTracing));
            const auto scratchHandle = graph.ImportBuffer(
                RHIBufferRef(manager.GetTopLevelScratchBuffer()), RHIResourceState::Common);
            const auto instanceHandle = graph.ImportBuffer(
                RHIBufferRef(manager.GetInstanceBuffer()), RHIResourceState::Common);
            std::vector<RHIBuffer*> pendingScratch;
            manager.GatherPendingBuildScratchBuffers(pendingScratch);
            std::vector<RGBufferHandle> blasScratch;
            for (auto* scratch : pendingScratch)
                blasScratch.push_back(graph.ImportBuffer(RHIBufferRef(scratch), RHIResourceState::Common));
            std::vector<RGBufferHandle> geometry;
            if (!pendingScratch.empty())
            {
                for (const auto& mesh : plan.blasBuilds)
                {
                    for (const auto& geom : mesh.desc.geometries)
                    {
                        Require(geom.triangles.vertexBuffer && geom.triangles.indexBuffer,
                                "Rock proxy is missing indexed triangles");
                        geometry.push_back(graph.ImportBuffer(
                            RHIBufferRef(geom.triangles.vertexBuffer), RHIResourceState::Common));
                        geometry.push_back(graph.ImportBuffer(
                            RHIBufferRef(geom.triangles.indexBuffer), RHIResourceState::Common));
                    }
                }
            }
            const auto rayHandle = graph.ImportBuffer(rays, RHIResourceState::Common);
            const auto uniformHandle = graph.ImportBuffer(uniform, RHIResourceState::Common);
            const auto readbackHandle = graph.ImportBuffer(readback, RHIResourceState::CopyDest);
            desc.stride = sizeof(ShaderResult);
            desc.memoryType = RHIMemoryType::Default;
            desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopySrc;
            desc.debugName = "RockProxyOutput";
            const auto output = graph.CreateBuffer(desc);

            RayTracingSceneRecordingToken token;
            struct Build {};
            graph.AddPass<Build>("BuildRockProxyAS", RenderGraphPassType::RayTracing,
                [&](RenderGraphBuilder& builder, Build&)
                {
                    builder.Read(instanceHandle, RHIResourceState::AccelerationStructureBuildRead);
                    for (const auto handle : geometry)
                        builder.Read(handle, RHIResourceState::AccelerationStructureBuildRead);
                    for (const auto handle : blasScratch)
                        builder.Write(handle, RHIResourceState::UnorderedAccess);
                    builder.Write(scratchHandle, RHIResourceState::UnorderedAccess);
                    builder.Write(tlasHandle, RHIResourceState::AccelerationStructureBuildWrite);
                },
                [&](const Build&, RenderGraphPassContext& pass)
                {
                    if (!manager.RecordBuildCommands(pass.Commands(), token))
                        pass.MarkExecutionFailed("Rock proxy AS recording failed");
                });

            struct Trace
            {
                RGBufferHandle rays;
                RGBufferHandle uniform;
                RGBufferHandle output;
            };
            graph.AddPass<Trace>("TraceRockProxy", RenderGraphPassType::RayTracing,
                [&](RenderGraphBuilder& builder, Trace& state)
                {
                    builder.Read(tlasHandle, RHIResourceState::AccelerationStructureRead, RHIShaderStage::AllRayTracing);
                    state.rays = builder.Read(rayHandle, RHIResourceState::ShaderResource, RHIShaderStage::RayGeneration);
                    state.uniform = builder.Read(uniformHandle, RHIResourceState::ConstantBuffer, RHIShaderStage::RayGeneration);
                    state.output = builder.Write(output, MakeRGAccessDesc(
                        RHIResourceState::UnorderedAccess, RHIShaderStage::RayGeneration, RHIDiscardIntent::Discard));
                },
                [&](const Trace& state, RenderGraphPassContext& pass)
                {
                    auto* inputs = pass.GetBuffer(state.rays);
                    auto* constantsBuffer = pass.GetBuffer(state.uniform);
                    auto* results = pass.GetBuffer(state.output);
                    if (!inputs || !constantsBuffer || !results)
                    {
                        pass.MarkExecutionFailed("Rock proxy trace buffers unavailable");
                        return;
                    }
                    RHIDescriptorSetDesc bindings;
                    bindings.SetLayout(program.setLayout.Get()).BindAccelerationStructure(0, tlas.Get())
                        .BindBuffer(1, results).BindBuffer(2, constantsBuffer, 0, 256).BindBuffer(3, inputs);
                    const auto set = device.CreateDescriptorSet(bindings);
                    if (!set || !set->IsReadyForBinding(program.setLayout.Get()) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(set)))
                    {
                        pass.MarkExecutionFailed("Rock proxy trace descriptor admission failed");
                        return;
                    }
                    auto& commands = pass.Commands();
                    commands.SetPipeline(program.pipeline.Get());
                    commands.SetDescriptorSet(0, set.Get());
                    commands.DispatchRays({program.table.Get(), rayCount, 1, 1});
                });

            struct Copy
            {
                RGBufferHandle output;
                RGBufferHandle readback;
            };
            graph.AddPass<Copy>("ReadRockProxy", RenderGraphPassType::Copy,
                [&](RenderGraphBuilder& builder, Copy& state)
                {
                    state.output = builder.Read(output, RHIResourceState::CopySource);
                    state.readback = builder.Write(readbackHandle, RHIResourceState::CopyDest);
                    builder.SetExportState(readbackHandle, RHIResourceState::CopyDest);
                },
                [bytes](const Copy& state, RenderGraphPassContext& pass)
                {
                    auto* source = pass.GetBuffer(state.output);
                    auto* target = pass.GetBuffer(state.readback);
                    if (!source || !target)
                    {
                        pass.MarkExecutionFailed("Rock proxy readback buffers unavailable");
                        return;
                    }
                    pass.Commands().CopyBuffer(source, target, 0, 0, bytes);
                });
            graph.SetExportState(instanceHandle, RHIResourceState::Common);
            graph.SetExportState(scratchHandle, RHIResourceState::Common);
            graph.SetExportState(rayHandle, RHIResourceState::Common);
            for (const auto handle : geometry)
                graph.SetExportState(handle, RHIResourceState::Common);
            for (const auto handle : blasScratch)
                graph.SetExportState(handle, RHIResourceState::Common);
            RenderGraphCompileOptions options;
            options.queuePolicy = RGQueuePolicy::GraphicsOnly;
            options.capabilities = device.GetCapabilities();
            options.hasCapabilitySnapshot = true;
            RenderGraphValidationAccess::Compile(graph, options);
            Require(graph.GetCompileStats().compileValid && context.BeginFrame(), "Rock proxy graph admission failed");
            RenderGraphValidationAccess::Execute(graph, *context.GetGraphicsContext());
            if (!graph.DidPassSucceed(0, "BuildRockProxyAS") || !graph.DidPassSucceed(1, "TraceRockProxy") ||
                !graph.DidPassSucceed(2, "ReadRockProxy") || graph.GetRecordedPassCount() != 3 ||
                !context.AdoptRenderGraphExecution(RenderGraphValidationAccess::TakeExecution(graph)))
            {
                manager.ReleaseUnsubmitted(token);
                Require(context.AbortFrame(), "Rock proxy graph abort failed");
                throw std::runtime_error("Rock proxy graph recording failed");
            }
            RenderGraphValidationAccess::Reset(graph);
            const auto point = context.EndFrame();
            Require(context.DrainForShutdown() && point.value != 0 && manager.NotifySubmission(token),
                    "Rock proxy queue acceptance or GPU completion failed");
            std::vector<ShaderResult> result(rayCount);
            const void* mapped = readback->Map();
            Require(mapped != nullptr, "Cannot map rock proxy ray output");
            std::memcpy(result.data(), mapped, bytes);
            readback->Unmap();
            return result;
        }

        inline void CheckNative(IRHIDevice& device)
        {
            const auto report = device.GetNativeValidationDiagnostics();
            Require(report.available && report.enabled && report.readComplete && report.warningCount == 0 &&
                    report.errorCount == 0 && report.corruptionCount == 0,
                    "Rock proxy requires a complete and clean native validation report");
        }

        inline std::vector<Hit> ExportHits(const fs::path& output, uint32 cut,
                                          std::span<const ShaderResult> results, std::span<const Instance> instances,
                                          std::span<const Ray> rays, std::span<const Hit> reference)
        {
            std::ofstream stream(output / ("cut-" + std::to_string(cut) + ".csv"), std::ios::binary);
            stream.exceptions(std::ios::failbit | std::ios::badbit);
            stream.imbue(std::locale::classic());
            stream << std::setprecision(std::numeric_limits<float>::max_digits10);
            stream << "ray,hit,distance,instance,primitive,material\n";
            std::vector<Hit> hits;
            hits.reserve(results.size());
            for (size_t i = 0; i < results.size(); ++i)
            {
                const auto& item = results[i];
                const auto& hit = item.hit;
                Require(item.cut == cut && item.ray == i && item.marker == RVX_RESULT_MARKER &&
                        item.reserved == 0 && hit.valid <= 1, "Rock proxy dispatch produced stale or invalid output");
                uint32 material = 0;
                if (hit.valid)
                {
                    Require(hit.instance < instances.size() && std::isfinite(hit.distance) &&
                            hit.distance >= rays[i].tMin && hit.distance <= rays[i].tMax &&
                            hit.primitive < RVX_TRIANGLE_COUNTS[RockIndex(instances[hit.instance].meshIndex)],
                            "Rock proxy hit falls outside the admitted source geometry or ray segment");
                    material = instances[hit.instance].material;
                }
                else
                {
                    Require(hit.distance == -1.0f && hit.instance == RVX_INVALID_HIT &&
                            hit.primitive == RVX_INVALID_HIT, "Rock proxy miss carries stale hit data");
                }
                stream << i << ',' << hit.valid << ',' << hit.distance << ',' << hit.instance << ','
                       << hit.primitive << ',' << material << '\n';
                hits.push_back(hit);
            }
            stream.close();
            Require(reference.empty() ||
                    (reference.size() == hits.size() && std::equal(hits.begin(), hits.end(), reference.begin())),
                    "Rock proxy hit values changed with the cut");
            return hits;
        }
    }

    inline void Run(RHIBackendType backend, std::span<const Resource::CookedMeshRecord> meshes,
                    std::span<const Instance> instances, std::span<const Ray> rays,
                    const std::filesystem::path& shaderPath, const std::filesystem::path& output,
                    std::span<const uint32> cutIds)
    {
        using namespace Detail;
        Validate(meshes, instances, rays, cutIds, output);
        Require(backend == RHIBackendType::DX12 || backend == RHIBackendType::Vulkan, "Unknown rock proxy backend");
        Require(fs::is_regular_file(shaderPath) && fs::file_size(shaderPath) <= 64 * 1024,
                "Expected a bounded RockProxy.hlsl file");
        std::ifstream stream(shaderPath, std::ios::binary);
        const std::string shader{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
        Require(!shader.empty() && !stream.bad(), "Could not read the proxy shader");

        RenderContextConfig config;
        config.backendType = backend;
        config.enableValidation = true;
        config.allowSoftwareAdapter = false;
        RenderContext context;
        Require(context.Initialize(config), "Rock proxy could not create the requested hardware device");
        auto& device = *context.GetDevice();
        const auto& caps = device.GetCapabilities();
        Require(device.GetBackendType() == backend && !caps.adapterName.empty() &&
                !IsSoftwareAdapterName(caps.adapterName) && caps.supportsRaytracingPipeline,
                "Rock proxy hardware ray tracing unavailable");
        Require(std::all_of(caps.adapterName.begin(), caps.adapterName.end(),
                            [](unsigned char c) { return c >= 0x20; }), "Invalid adapter name");
        CheckNative(device);

        RegisteredRocks rocks;
        rocks.Initialize(device, meshes, instances);
        const auto program = Compile(device, backend, shaderPath.string(), shader);
        const auto rayBuffer = Upload(device, rays, RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
                                      "RockProxyRays");
        Require(fs::create_directory(output), "Cannot create rock proxy output directory");
        std::vector<uint32> candidates(instances.size());
        for (uint32 i = 0; i < candidates.size(); ++i)
            candidates[i] = i;

        std::vector<RHIRayTracingInstanceRecord> initialInstances;
        std::vector<Hit> reference;
        RayTracingTLASStructuralSignature signature;
        struct Replay
        {
            uint32 cut = 0;
            RayTracingSceneManagerStats stats;
            RHIResourceInstanceId tlasStorage;
        };
        std::vector<Replay> replays;
        for (const uint32 cut : cutIds)
        {
            const auto plan = BuildRayTracingSceneBuildPlan(rocks.scene, candidates, rocks.resources.GetRegistry());
            Require(plan.blasBuilds.size() == RVX_MESH_IDS.size() && plan.instances.size() == instances.size() &&
                    plan.skips.empty(), "Rock proxy scene planning rejected a source object");
            Require(rocks.manager.Prepare(plan), "Rock proxy scene preparation failed");
            const auto nativeInstances = SnapshotInstances(rocks.manager, instances);
            if (replays.empty())
            {
                initialInstances = nativeInstances;
                signature = rocks.manager.GetPreparedTLASStructuralSignature();
            }
            else
            {
                Require(signature == rocks.manager.GetPreparedTLASStructuralSignature() &&
                        std::memcmp(initialInstances.data(), nativeInstances.data(),
                                    nativeInstances.size() * sizeof(nativeInstances[0])) == 0,
                        "Rock proxy instance transforms, BLAS addresses, or structure changed");
            }

            const auto result = Dispatch(context, program, rocks.manager, plan, rayBuffer,
                                         static_cast<uint32>(rays.size()), cut);
            CheckNative(device);
            const auto& stats = rocks.manager.GetStats();
            const auto storage = rocks.manager.GetTopLevelAS()->GetStorageBuffer()->GetResourceInstanceId();
            const auto& execution = rocks.manager.GetExecutionReceipt();
            const size_t newBuilds = replays.empty() ? RVX_MESH_IDS.size() : 0;
            Require(stats.requestedBLASCount == RVX_MESH_IDS.size() && stats.cachedBLASCount == RVX_MESH_IDS.size() &&
                    stats.createdBLASCount == newBuilds && stats.recordedBLASBuildCount == newBuilds &&
                    stats.reusedBLASCount == RVX_MESH_IDS.size() - newBuilds &&
                    stats.evictedBLASCount == 0 && stats.instanceCount == instances.size() &&
                    stats.submittedTLASBuild && execution.HasSubmittedTopLevelStorage(storage) &&
                    execution.tlasGeneration == stats.tlasGeneration &&
                    stats.tlasGeneration > (replays.empty() ? 0u : replays.back().stats.tlasGeneration) &&
                    execution.structuralSignature == signature, "Rock proxy BLAS cache or TLAS receipt changed");

            auto hits = ExportHits(output, cut, result, instances, rays, reference);
            if (replays.empty())
                reference = std::move(hits);
            replays.push_back({cut, stats, storage});
        }

        std::array<size_t, 2> hitCounts{};
        size_t misses = 0;
        for (const Hit& hit : reference)
        {
            if (hit.valid)
                ++hitCounts[RockIndex(instances[hit.instance].meshIndex)];
            else
                ++misses;
        }
        Require(hitCounts[0] && hitCounts[1] && misses, "The rock fixture must hit both source materials and miss");
        std::ofstream summary(output / "result.json", std::ios::binary);
        summary.exceptions(std::ios::failbit | std::ios::badbit);
        summary.imbue(std::locale::classic());
        const auto hash = [](const void* bytes, size_t count)
        {
            return Hash::FormatSHA256Digest(Hash::ComputeSHA256(bytes, count));
        };
        summary << "{\n"
                << "  \"schema\": \"RVX.Gorge.RockProxy.v1\",\n"
                << "  \"backend\": \"" << (backend == RHIBackendType::DX12 ? "dx12" : "vulkan") << "\",\n"
                << "  \"adapter\": " << std::quoted(caps.adapterName) << ",\n"
                << "  \"instances\": " << instances.size() << ",\n"
                << "  \"rays\": " << rays.size() << ",\n"
                << "  \"raySha256\": \"" << hash(rays.data(), rays.size_bytes()) << "\",\n"
                << "  \"shaderSha256\": \"" << hash(shader.data(), shader.size()) << "\",\n"
                << "  \"nativeInstanceRecordSha256\": \"" << hash(initialInstances.data(),
                      initialInstances.size() * sizeof(initialInstances[0])) << "\",\n"
                << "  \"structuralHash\": " << signature.hash << ",\n"
                << "  \"hitsByMaterial\": {\"11\": " << hitCounts[0] << ", \"12\": " << hitCounts[1] << "},\n"
                << "  \"misses\": " << misses << ",\n"
                << "  \"nativeWarningErrorCorruptionCount\": 0,\n"
                << "  \"replays\": [\n";
        for (size_t i = 0; i < replays.size(); ++i)
        {
            const auto& replay = replays[i];
            summary << "    {\"cut\": " << replay.cut << ", \"csv\": \"cut-" << replay.cut << ".csv\", "
                    << "\"createdBLAS\": " << replay.stats.createdBLASCount << ", \"reusedBLAS\": "
                    << replay.stats.reusedBLASCount << ", \"recordedBLAS\": " << replay.stats.recordedBLASBuildCount
                    << ", \"tlasStorage\": " << replay.tlasStorage.value << ", \"tlasGeneration\": "
                    << replay.stats.tlasGeneration << '}' << (i + 1 == replays.size() ? "" : ",") << '\n';
        }
        summary << "  ]\n}\n";
        summary.close();
    }
}
