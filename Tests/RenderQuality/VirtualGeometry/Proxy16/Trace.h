#pragma once

#include "Geometry.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <locale>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace RVX::Test::Proxy16
{
    namespace TraceDetail
    {
        namespace RP = RockProxy::Detail;
        using RP::Require;

        inline RayTracingSceneBuildPlan MakePlan(const Geometry& geometry)
        {
            static_assert(sizeof(Position) == 12);
            Require(geometry.blocks.size() >= 2 && geometry.blocks.size() <= 128 &&
                    geometry.instances.size() == 24, "Unexpected proxy block or instance inventory");
            RayTracingSceneBuildPlan plan;
            std::array<std::vector<uint8>, 2> visited;
            for (size_t i = 0; i < visited.size(); ++i)
                visited[i].resize(RP::RVX_TRIANGLE_COUNTS[i]);
            std::array<std::unordered_set<uint32>, 2> parts;
            std::unordered_set<uint64> buffers;
            for (const auto& block : geometry.blocks)
            {
                const auto rock = RP::RockIndex(block.mesh);
                const uint32 stride = geometry.narrow ? 2u : 4u;
                Require(parts[rock].insert(block.part).second && !block.positions.empty() &&
                        block.positions.size() <= RP::RVX_VERTEX_COUNTS[rock] &&
                        (!geometry.narrow || block.positions.size() <= 65536u) &&
                        !block.sourceTriangles.empty() && block.sourceTriangles.size() <= visited[rock].size() &&
                        block.indices.size() == 3 * block.sourceTriangles.size(), "Invalid proxy block shape");
                for (const auto triangle : block.sourceTriangles)
                {
                    Require(triangle < visited[rock].size() && !visited[rock][triangle],
                            "Duplicate or out-of-range source primitive");
                    visited[rock][triangle] = 1;
                }
                for (const auto index : block.indices)
                    Require(index < block.positions.size(), "Proxy block vertex out of range");
                for (const auto& position : block.positions)
                    Require(RP::IsFinite(position), "Nonfinite proxy position");

                for (auto* buffer : {block.vertices.Get(), block.elements.Get()})
                    Require(buffer && buffer->GetMemoryType() == RHIMemoryType::Default &&
                            buffer->GetResourceInstanceId().value &&
                            buffers.insert(buffer->GetResourceInstanceId().value).second,
                            "Missing, shared or non-local proxy buffer");
                Require(block.vertices->GetSize() == block.positions.size() * sizeof(Position) &&
                        block.elements->GetSize() == block.indices.size() * stride,
                        "Proxy source stream byte count changed");

                // One immutable local generation per mesh in this private
                // manager. The part and exact IB resource identity distinguish
                // independent blocks without enrolling the original L0 mesh.
                auto& build = plan.blasBuilds.emplace_back();
                build.key.mesh = {block.mesh, 1u};
                build.key.meshId = (uint64{block.mesh} << 32u) | 1u;
                build.key.meshContentRevision = block.elements->GetResourceInstanceId().value;
                build.key.submeshIndex = block.part;
                build.desc.debugName = "Proxy16BlockBLAS";
                auto& desc = build.desc.geometries.emplace_back();
                desc.type = RHIRayTracingGeometryType::Triangles;
                desc.flags = RHIRayTracingGeometryFlags::Opaque;
                desc.triangles.vertexBuffer = block.vertices.Get();
                desc.triangles.vertexStride = sizeof(Position);
                desc.triangles.vertexFormat = RHIFormat::RGB32_FLOAT;
                desc.triangles.vertexCount = static_cast<uint32>(block.positions.size());
                desc.triangles.indexBuffer = block.elements.Get();
                desc.triangles.indexFormat = geometry.narrow ? RHIFormat::R16_UINT : RHIFormat::R32_UINT;
                desc.triangles.indexCount = static_cast<uint32>(block.indices.size());
                Require(static_cast<bool>(ValidateRHIRayTracingGeometryDesc(desc)),
                        "Invalid indexed proxy BLAS input");
            }
            for (size_t i = 0; i < visited.size(); ++i)
            {
                Require(std::find(visited[i].begin(), visited[i].end(), uint8{0}) == visited[i].end(),
                        "Incomplete proxy primitive coverage");
                for (uint32 part = 0; part < parts[i].size(); ++part)
                    Require(parts[i].contains(part), "Noncontiguous proxy part identities");
            }

            std::array<uint32, 2> counts{};
            for (uint32 i = 0; i < geometry.instances.size(); ++i)
            {
                const auto& source = geometry.instances[i];
                const auto rock = RP::RockIndex(source.meshIndex);
                const float determinant = glm::determinant(Mat3(RP::WorldMatrix(source)));
                Require(source.material == RP::RVX_MATERIAL_IDS[rock] && RP::IsFinite(source.transform) &&
                        std::isfinite(determinant) && determinant > 1.e-12f, "Invalid proxy instance");
                ++counts[rock];
                for (uint32 j = 0; j < geometry.blocks.size(); ++j)
                {
                    const auto& block = geometry.blocks[j];
                    if (block.mesh != source.meshIndex)
                        continue;
                    ++plan.blasBuilds[j].instanceCount;
                    const auto id = static_cast<uint32>(plan.instances.size());
                    auto& instance = plan.instances.emplace_back();
                    instance.blasIndex = j;
                    instance.objectIndex = i;
                    instance.submeshIndex = block.part;
                    instance.entityId = i + 1u;
                    instance.materialId = source.material;
                    instance.materialContentRevision = 1;
                    instance.material.materialId = source.material;
                    std::copy(source.transform.begin(), source.transform.end(), instance.desc.transform);
                    instance.desc.instanceId = id;
                    instance.desc.instanceMask = 0xffu;
                    instance.desc.flags = RHIRayTracingInstanceFlags::ForceOpaque;
                }
            }
            Require(counts == std::array<uint32,2>{9,15} &&
                    plan.instances.size() == 9 * parts[0].size() + 15 * parts[1].size(),
                    "Missing or extra expanded rock instances");
            plan.stats.candidateObjectCount = geometry.instances.size();
            plan.stats.drawItemCount = plan.instances.size();
            plan.stats.blasBuildCount = plan.blasBuilds.size();
            plan.stats.instanceCount = plan.instances.size();
            return plan;
        }

        inline std::vector<RHIRayTracingInstanceRecord> Snapshot(
            RayTracingSceneManager& manager, const RayTracingSceneBuildPlan& plan)
        {
            auto* buffer = manager.GetInstanceBuffer();
            std::vector<RHIRayTracingInstanceRecord> records(plan.instances.size());
            const auto bytes = records.size() * sizeof(records[0]);
            Require(buffer && buffer->GetSize() >= bytes &&
                    manager.GetTopLevelBuildDesc().GetInstanceCount() == records.size(),
                    "Incomplete native TLAS instance input");
            const auto* mapped = buffer->Map();
            Require(mapped != nullptr, "Cannot inspect native TLAS instances");
            std::memcpy(records.data(), mapped, bytes);
            buffer->Unmap();
            std::vector<uint64> addresses(plan.blasBuilds.size());
            for (size_t i = 0; i < records.size(); ++i)
            {
                const auto& row = records[i];
                const auto& item = plan.instances[i];
                auto& address = addresses[item.blasIndex];
                if (!address)
                    address = row.accelerationStructureAddress;
                const auto expected = PackRHIRayTracingInstanceRecord(item.desc, address);
                Require(address && row.accelerationStructureAddress == address &&
                        row.instanceIdAndMask == (0xff000000u | static_cast<uint32>(i)) &&
                        row.instanceContributionAndFlags == expected.instanceContributionAndFlags &&
                        std::equal(std::begin(row.transform), std::end(row.transform), item.desc.transform),
                        "Stale transform, identity or BLAS binding");
            }
            Require(std::unordered_set<uint64>(addresses.begin(), addresses.end()).size() == addresses.size(),
                    "Different proxy blocks share a BLAS");
            return records;
        }

        inline void Remap(std::vector<RP::ShaderResult>& results, uint32 cut, const Geometry& geometry,
                          const RayTracingSceneBuildPlan& plan)
        {
            for (size_t i = 0; i < results.size(); ++i)
            {
                auto& row = results[i];
                auto& hit = row.hit;
                Require(row.cut == cut && row.ray == i && row.marker == RP::RVX_RESULT_MARKER &&
                        !row.reserved && hit.valid <= 1, "Stale proxy shader result");
                if (!hit.valid)
                    continue; // ExportHits also validates the complete miss sentinel.
                Require(hit.instance < plan.instances.size(), "Unexpected TLAS hit ID");
                const auto& instance = plan.instances[hit.instance];
                const auto& block = geometry.blocks[instance.blasIndex];
                Require(hit.primitive < block.sourceTriangles.size() &&
                        block.mesh == geometry.instances[instance.objectIndex].meshIndex,
                        "Hit outside the corresponding source block");
                hit.instance = instance.objectIndex;
                hit.primitive = block.sourceTriangles[hit.primitive];
            }
        }
    }

    inline void Trace(RenderContext& context, const Geometry& geometry, std::span<const RockProxy::Ray> rays,
                      std::span<const uint32> cuts, const std::filesystem::path& shaderPath,
                      const std::filesystem::path& output)
    {
        namespace RP = RockProxy::Detail;
        namespace fs = std::filesystem;
        using RP::Require;
        Require(context.GetDevice() && fs::is_directory(output) && !fs::exists(output/"trace.json") &&
                fs::is_regular_file(shaderPath) && fs::file_size(shaderPath) <= 65536u,
                "Invalid proxy context, shader or output path");
        Require(cuts.size() >= 3 && cuts.size() <= 64 &&
                std::unordered_set<uint32>(cuts.begin(), cuts.end()).size() == cuts.size(),
                "Expected distinct proxy cut IDs");
        for (auto cut : cuts)
            Require(!fs::exists(output / ("cut-" + std::to_string(cut) + ".csv")), "Existing proxy CSV");
        Require(rays.size() >= 4 && rays.size() <= 4096, "Invalid finite segment count");
        for (const auto& ray : rays)
        {
            const Vec3 direction(ray.direction[0],ray.direction[1],ray.direction[2]);
            Require(RP::IsFinite(ray.origin) && RP::IsFinite(ray.direction) &&
                    std::abs(glm::dot(direction,direction)-1.f) < 1.e-5f &&
                    std::isfinite(ray.tMin) && std::isfinite(ray.tMax) &&
                    ray.tMin > 0 && ray.tMin < ray.tMax && ray.tMax <= 1.e6f,
                    "Invalid finite segment");
        }
        auto& device = *context.GetDevice();
        const auto backend = device.GetBackendType();
        const auto& caps = device.GetCapabilities();
        Require((backend == RHIBackendType::DX12 || backend == RHIBackendType::Vulkan) &&
                caps.supportsRaytracingPipeline && !caps.adapterName.empty() && !IsSoftwareAdapterName(caps.adapterName),
                "Expected native DX12 or Vulkan ray tracing");
        RP::CheckNative(device);
        const auto plan = TraceDetail::MakePlan(geometry);
        std::ifstream file(shaderPath, std::ios::binary);
        const std::string shader{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        Require(!shader.empty() && !file.bad(), "Failed to read proxy shader");
        const auto program = RP::Compile(device,backend,shaderPath.string(),shader);
        const auto rayBuffer = RP::Upload(device,rays,RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
                                          "Proxy16Rays");
        RayTracingSceneManager manager;
        manager.Initialize(&device);
        manager.SetBLASCompactionEnabled(false);
        Require(manager.IsSupported(), "Unsupported proxy manager");
        std::vector<RHIRayTracingInstanceRecord> initial;
        std::vector<RP::Hit> reference;
        RayTracingTLASStructuralSignature signature;
        struct Replay
        {
            uint32 cut;
            uint64 storage;
            RayTracingSceneManagerStats stats;
        };
        std::vector<Replay> replays;
        for (auto cut : cuts)
        {
            Require(manager.Prepare(plan), "Cannot prepare proxy BLAS/TLAS");
            auto records = TraceDetail::Snapshot(manager,plan);
            if (initial.empty())
            {
                initial = std::move(records);
                signature = manager.GetPreparedTLASStructuralSignature();
            }
            else
                Require(signature == manager.GetPreparedTLASStructuralSignature() &&
                        initial.size() == records.size() &&
                        !std::memcmp(initial.data(),records.data(),records.size()*sizeof(records[0])),
                        "Proxy TLAS structure or native bindings changed between cuts");

            // Dispatch completes its graphics submission before returning and
            // notifies the manager with the exact recording token.
            auto results = RP::Dispatch(context,program,manager,plan,rayBuffer,static_cast<uint32>(rays.size()),cut);
            RP::CheckNative(device);
            const auto& stats = manager.GetStats();
            const auto storage = manager.GetTopLevelAS()->GetStorageBuffer()->GetResourceInstanceId();
            const auto& receipt = manager.GetExecutionReceipt();
            const size_t blocks = geometry.blocks.size();
            const size_t built = replays.empty() ? blocks : 0;
            Require(results.size() == rays.size() && stats.requestedBLASCount == blocks &&
                    stats.cachedBLASCount == blocks && stats.createdBLASCount == built &&
                    stats.recordedBLASBuildCount == built && stats.reusedBLASCount == blocks-built &&
                    !stats.evictedBLASCount && !manager.HasPendingBLASCompaction() &&
                    stats.instanceCount == plan.instances.size() && stats.submittedTLASBuild &&
                    !stats.resourceByteAccountingOverflowed && stats.cachedBLASAccelerationStructureBytes &&
                    stats.topLevelAccelerationStructureBytes && receipt.HasSubmittedTopLevelStorage(storage) &&
                    receipt.structuralSignature == signature && receipt.tlasGeneration == stats.tlasGeneration &&
                    stats.tlasGeneration > (replays.empty() ? 0u : replays.back().stats.tlasGeneration),
                    "Invalid proxy cache or submission receipt");
            TraceDetail::Remap(results,cut,geometry,plan);
            auto hits = RP::ExportHits(output,cut,results,geometry.instances,rays,reference);
            if (reference.empty())
                reference = std::move(hits);
            replays.push_back({cut,storage.value,stats});
        }
        manager.Shutdown();
        RP::CheckNative(device);
        std::array<size_t,2> hits{};
        size_t misses = 0;
        for (const auto& hit : reference)
            if (hit.valid)
                ++hits[RP::RockIndex(geometry.instances[hit.instance].meshIndex)];
            else
                ++misses;
        Require(hits[0] && hits[1] && misses, "Expected both rock materials and shortened misses");

        const auto hash = [](const void* p, size_t n) { return Hash::FormatSHA256Digest(Hash::ComputeSHA256(p,n)); };
        std::ofstream out(output/"trace.json", std::ios::binary);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        out.imbue(std::locale::classic());
        out << "{\"schema\":\"RVX.Gorge.Proxy16.Trace.v1\",\"backend\":\""
            << (backend == RHIBackendType::DX12 ? "dx12" : "vulkan") << "\",\"adapter\":" << std::quoted(caps.adapterName)
            << ",\"narrow\":" << (geometry.narrow ? "true" : "false") << ",\"blocks\":" << geometry.blocks.size()
            << ",\"instances\":" << geometry.instances.size() << ",\"tlasInstances\":" << plan.instances.size()
            << ",\"uniqueBLAS\":" << plan.blasBuilds.size() << ",\"rays\":" << rays.size()
            << ",\"raySha256\":\"" << hash(rays.data(),rays.size_bytes())
            << "\",\"shaderSha256\":\"" << hash(shader.data(),shader.size())
            << "\",\"nativeInstanceRecordSha256\":\"" << hash(initial.data(),initial.size()*sizeof(initial[0]))
            << "\",\"structuralHash\":" << signature.hash << ",\"hitsByMaterial\":{\"11\":" << hits[0]
            << ",\"12\":" << hits[1] << "},\"misses\":" << misses << ",\"nativeWarningErrorCorruptionCount\":0,"
            << "\"byteScope\":\"RayTracingSceneManager tracked resource sizes after submission. Excludes input VB/IB, "
               "retirement queue, allocator overhead, pipeline, shader table and test buffers.\",\"replays\":[";
        for (size_t i = 0; i < replays.size(); ++i)
        {
            const auto& replay = replays[i];
            const auto& s = replay.stats;
            out << (i ? "," : "") << "{\"cut\":" << replay.cut << ",\"csv\":\"cut-" << replay.cut << ".csv\""
                << ",\"createdBLAS\":" << s.createdBLASCount << ",\"reusedBLAS\":" << s.reusedBLASCount
                << ",\"recordedBLAS\":" << s.recordedBLASBuildCount << ",\"tlasStorage\":" << replay.storage
                << ",\"tlasGeneration\":" << s.tlasGeneration << ",\"blasBytes\":" << s.cachedBLASAccelerationStructureBytes
                << ",\"blasScratchBytes\":" << s.cachedBLASScratchBytes
                << ",\"releasedBLASScratchBytes\":" << s.releasedBLASScratchBytes
                << ",\"tlasBytes\":" << s.topLevelAccelerationStructureBytes
                << ",\"tlasScratchBytes\":" << s.topLevelScratchBytes << ",\"instanceBufferBytes\":" << s.instanceBufferBytes
                << ",\"materialMetadataBufferBytes\":" << s.materialMetadataBufferBytes
                << ",\"alphaMetadataBufferBytes\":" << s.alphaMetadataBufferBytes
                << ",\"totalTrackedResourceBytes\":" << s.totalTrackedResourceBytes << '}';
        }
        out << "]}\n";
        out.close();
    }
}
