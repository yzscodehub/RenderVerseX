#pragma once

// This header is only compiled into a disposable qualification executable.
#include "RHI/RHIBuffer.h"
#include "Render/RayTracing/RayTracingScene.h"
#include "Render/RayTracing/RayTracingSceneManager.h"
#include "Render/Renderer/RenderScene.h"
#include "Resources/RenderResourceRegistry.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <locale>
#include <mutex>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>

namespace RVX::GorgeInventory
{
    class Capture final
    {
    public:
        Capture(IRHIDevice* device, uint64 sequence, uint64 request)
            : m_device(device), m_sequence(sequence), m_request(request)
        {
            std::lock_guard lock(s_mutex);
            if (!m_device || !m_sequence || !m_request || s_active)
                throw std::runtime_error("Invalid or overlapping Gorge inventory frame");
            s_active = this;
        }

        Capture(const Capture&) = delete;
        Capture& operator=(const Capture&) = delete;

        ~Capture()
        {
            std::lock_guard lock(s_mutex);
            s_active = nullptr;
        }

        static void Observe(const RenderScene& scene, const RenderResourceRegistry* resources,
                            std::span<const uint32> coarse, bool requested, bool enabled)
        {
            std::lock_guard lock(s_mutex);
            if (!s_active)
                return;
            if (!resources || requested || enabled || ++s_active->m_count != 1)
            {
                s_active->m_valid = false;
                return;
            }
            s_active->Collect(scene, *resources, coarse);
        }

        void Publish(uint64 completion)
        {
            std::lock_guard lock(s_mutex);
            if (!m_valid || m_count != 1 || !completion || m_summary.empty())
                throw std::runtime_error("Missing unique, complete RT inventory");
            std::printf("RVX_GORGE_INVENTORY %llu %llu %llu %s\n",
                        static_cast<unsigned long long>(m_sequence),
                        static_cast<unsigned long long>(m_request),
                        static_cast<unsigned long long>(completion), m_summary.c_str());
        }

    private:
        void Collect(const RenderScene& scene, const RenderResourceRegistry& resources,
                     std::span<const uint32> coarse)
        {
            // Match the GI owner. Never discard offscreen occluders to fit the table.
            RayTracingSceneOptions options;
            options.includeTransparent = true;
            std::vector<uint32> all(scene.GetObjectCount());
            std::iota(all.begin(), all.end(), 0u);
            const auto plan = BuildRayTracingSceneBuildPlan(scene, all, resources, options);

            // Use a separate manager. Allocate its actual resources and packed
            // tables, but never record a BLAS/TLAS build or dispatch any GI rays.
            RayTracingSceneManager lab;
            lab.Initialize(m_device);
            const bool prepared = lab.Prepare(plan);
            const auto& stats = lab.GetStats();
            const auto& counts = plan.stats;
            std::set<uint32> coarseObjects(coarse.begin(), coarse.end());
            std::set<uint32> retained, maskedObjects;
            size_t outside = 0;
            using BufferSet = std::set<RHIBuffer*>;
            std::array<BufferSet, 4> streams, masked;
            for (const auto& instance : plan.instances)
            {
                retained.insert(instance.objectIndex);
                if (!coarseObjects.contains(instance.objectIndex))
                    ++outside;
                const auto& a = instance.alphaTest;
                if (a.enabled)
                    maskedObjects.insert(instance.objectIndex);
                const std::array<RHIBuffer*, 4> buffers{
                    a.hasIndexBuffer ? a.indexBuffer : nullptr, a.hasUVBuffer ? a.uvBuffer : nullptr,
                    a.hasNormalBuffer ? a.normalBuffer : nullptr, a.hasTangentBuffer ? a.tangentBuffer : nullptr};
                for (size_t i = 0; i < buffers.size(); ++i)
                {
                    if (buffers[i])
                    {
                        streams[i].insert(buffers[i]);
                        if (a.enabled)
                            masked[i].insert(buffers[i]);
                    }
                }
            }

            size_t unavailableTextures = 0;
            for (const uint64 id : lab.GetInstanceMaterialTextureTable())
            {
                const RenderResourceHandle handle{static_cast<uint32>(id >> 32), static_cast<uint32>(id)};
                const auto* texture = resources.ResolveTexture(handle);
                if (!texture || !texture->texture || !texture->accessSnapshot.subresourceOverrides.empty())
                    ++unavailableTextures;
            }
            const auto& records = lab.GetMaterialRecords();
            const auto& geometry = lab.GetGeometryRecords();
            if (records.size() != plan.instances.size() || records.size() != geometry.size())
                throw std::runtime_error("Partial RT metadata upload");
            size_t policy = 0, shaderMaterial = 0, badIndex = 0, badNormal = 0;
            size_t badTangent = 0, badSampling = 0;
            for (size_t i = 0; i < records.size(); ++i)
            {
                const auto& material = records[i];
                const auto& g = geometry[i];
                const auto& a = plan.instances[i].alphaTest;
                if (material.sourceMaterialValid!=1 || (material.sourceTextureFlags & ~31u)!=0 ||
                    material.shadingModel==1 || material.shadingModel>3)
                    ++policy;
                const auto finite = [](const Vec4& value) {
                    return std::isfinite(value.x) && std::isfinite(value.y) &&
                           std::isfinite(value.z) && std::isfinite(value.w);
                };
                if ((material.shadingModel!=2 && material.workflow!=0) ||
                    !finite(material.baseColorFactor) || !finite(material.materialFactors) ||
                    !finite(material.specularColorAndFactor) || !finite(material.clearcoatAndTransmission) ||
                    !finite(material.volumeParameters) || !finite(material.attenuationColor))
                    ++shaderMaterial;

                // Check presence and actual table addressing independently
                // of whether that table fits the per-shader binding count.
                using Flags = RayTracingInstanceAlphaMetadataFlags;
                const auto has = [&](Flags flag) { return HasFlag(static_cast<Flags>(g.flags), flag); };
                const auto bound = [](const auto& table, uint32 index, RHIBuffer* source) {
                    return source && index < table.size() && table[index] == source;
                };
                if (!has(Flags::HasIndexBuffer) ||
                    has(Flags::IndexFormatUInt16) == has(Flags::IndexFormatUInt32) ||
                    !bound(lab.GetInstanceAlphaIndexBufferTable(),g.indexBufferTableIndex,a.indexBuffer))
                    ++badIndex;
                if (!has(Flags::HasNormalBuffer) ||
                    !bound(lab.GetInstanceAlphaNormalBufferTable(),g.normalBufferTableIndex,a.normalBuffer))
                    ++badNormal;
                using Material = RayTracingMaterialMetadataFlags;
                const bool texturedNormal = HasRayTracingMaterialFlag(material.flags,Material::HasNormalTexture);
                if (texturedNormal && (!has(Flags::HasTangentBuffer) ||
                    !bound(lab.GetInstanceAlphaTangentBufferTable(),g.tangentBufferTableIndex,a.tangentBuffer)))
                    ++badTangent;
                const auto sample = [&](Material flag, uint32 index,
                                        const RayTracingInstanceTextureSamplingMetadata& sampling) {
                    return !HasRayTracingMaterialFlag(material.flags,flag) ||
                           (has(Flags::HasUVBuffer) && index < lab.GetInstanceMaterialTextureTable().size() &&
                            bound(lab.GetInstanceAlphaUVBufferTable(),g.uvBufferTableIndex,a.uvBuffer) &&
                            sampling.uvSet == g.baseColorUVSet && (sampling.samplerFlags & ~31u) == 0);
                };
                if (!sample(Material::HasBaseColorTexture,material.baseColorTextureTableIndex,
                            material.baseColorTextureSampling) ||
                    !sample(Material::HasMetallicRoughnessTexture,material.metallicRoughnessTextureTableIndex,
                            material.metallicRoughnessTextureSampling) ||
                    !sample(Material::HasNormalTexture,material.normalTextureTableIndex,
                            material.normalTextureSampling) ||
                    !sample(Material::HasEmissiveTexture,material.emissiveTextureTableIndex,
                            material.emissiveTextureSampling))
                    ++badSampling;
            }
            std::ostringstream row;
            row.imbue(std::locale::classic());
            row << all.size() << ' ' << coarseObjects.size() << ' ' << counts.candidateObjectCount
                << ' ' << counts.drawItemCount << ' ' << retained.size() << ' ' << plan.instances.size()
                << ' ' << counts.blasBuildCount << ' ' << outside << ' ' << counts.alphaTestedInstanceCount
                << ' ' << maskedObjects.size() << ' ' << plan.maskedMetadataComplete << ' ' << plan.skips.size()
                << ' ' << stats.supported << ' ' << prepared << ' ' << stats.prepared
                << ' ' << static_cast<uint32>(stats.fallbackCode) << ' ' << stats.recordedBLASBuildCount
                << ' ' << stats.recordedTLASBuild << ' ' << stats.submittedTLASBuild
                << ' ' << stats.totalTrackedResourceBytes << ' ' << stats.resourceByteAccountingOverflowed
                << ' ' << lab.GetInstanceMaterialTextureTable().size()
                << ' ' << lab.GetInstanceAlphaTextureTable().size() << ' ' << unavailableTextures
                << ' ' << policy << ' ' << shaderMaterial << ' ' << badIndex << ' ' << badNormal
                << ' ' << badTangent << ' ' << badSampling;
            const std::array<const std::vector<RHIBuffer*>*, 4> tables{
                &lab.GetInstanceAlphaIndexBufferTable(), &lab.GetInstanceAlphaUVBufferTable(),
                &lab.GetInstanceAlphaNormalBufferTable(), &lab.GetInstanceAlphaTangentBufferTable()};
            for (size_t i = 0; i < tables.size(); ++i)
            {
                const auto& table = *tables[i];
                const BufferSet actual(table.begin(), table.end());
                uint64 bytes = 0;
                size_t missingAccess = 0;
                size_t copySources = 0;
                for (auto* buffer : actual)
                {
                    RHIBufferAccessSnapshot access;
                    if (!buffer || !resources.ResolveMeshBufferAccess(buffer, access))
                        ++missingAccess;
                    if (buffer)
                    {
                        bytes += buffer->GetSize();
                        if (HasFlag(buffer->GetUsage(),RHIBufferUsage::CopySrc))
                            ++copySources;
                    }
                }
                row << ' ' << table.size() << ' ' << masked[i].size() << ' ' << bytes << ' '
                    << (actual == streams[i] && table.size() == streams[i].size()) << ' ' << missingAccess
                    << ' ' << copySources;
            }
            for (const auto& skip : plan.skips)
                row << ' ' << static_cast<uint32>(skip.reason);
            m_summary = row.str();
        }

        inline static std::mutex s_mutex;
        inline static Capture* s_active = nullptr;
        IRHIDevice* m_device = nullptr;
        uint64 m_sequence = 0;
        uint64 m_request = 0;
        uint32 m_count = 0;
        bool m_valid = true;
        std::string m_summary;
    };
}
