#pragma once

#include "RayTracing/SceneGIMaterial.h"
#include "RayTracing/SceneGIScreenBounds.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Renderer/RenderScene.h"
#include "Renderer/SceneDrawPreparation.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace RVX::SceneGIScreen
{
    // Row zero holds the tag, eligible count, global fallback flag and end
    // of the slot prefix. The remaining prefix is indexed by GBuffer3. Its
    // representative row supplies coefficients only, never geometry. Pairs
    // of world-space min/max rows after the prefix bound transparent surfaces.
    struct Slot
    {
        uint32 materialRow = 0xffffffffu;
        uint32 slot = 0;
        uint32 generation = 0;
        uint32 eligible = 0;
    };
    static_assert(sizeof(Slot) == 16);

    namespace Detail
    {
        using Material = RayTracingInstanceMaterialMetadata;
        using Geometry = RayTracingInstanceAlphaMetadata;
        using Flag = RayTracingMaterialMetadataFlags;

        struct SurfaceKey
        {
            uint64 entity;
            uint32 submesh;
            bool operator==(const SurfaceKey&) const = default;
        };

        struct SurfaceHash
        {
            size_t operator()(SurfaceKey key) const noexcept
            {
                return std::hash<uint64>{}(key.entity ^ (uint64{key.submesh} * 0x9e3779b97f4a7c15ull));
            }
        };

        inline bool Stationary(const RenderObject& object, const RayTracingTLASStructuralRecord& record,
                               const RenderMeshResourceData& mesh, const ViewData& view, uint32 textures)
        {
            // Rigid BLAS admission alone says nothing about transform motion.
            if ((record.geometryClassification != RayTracingGeometryClassification::Rigid &&
                 record.geometryClassification != RayTracingGeometryClassification::Static) ||
                !object.drawable || !object.previousWorldMatrixValid || object.HasSkinningData() ||
                object.meshContentRevision != record.meshContentRevision ||
                object.previousWorldMatrix != object.worldMatrix ||
                mesh.HasVegetationWindWeights(record.submeshIndex))
                return false;
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 4; ++r)
                    if (!std::isfinite(object.worldMatrix[c][r]))
                        return false;
            // The upload-time wind classifier covers a subset of UV1 index
            // formats. Raster landscape mixing also depends on a UV1 marker.
            const bool landscape = (view.natureAttributeFlags & ViewData::RVX_LANDSCAPE_ATTRIBUTES) &&
                                   (textures & 7u) == 7u;
            if (landscape || view.HasVegetationWind() ||
                (view.natureAttributeFlags & ViewData::RVX_FOLIAGE_ATTRIBUTES))
                for (const auto& buffer : mesh.buffers)
                    if (buffer.semantic == RenderMeshBufferSemantic::UV1)
                        return false;
            return true;
        }

        inline bool PlainOpaque(const RayTracingTLASStructuralRecord& record, const Material& material,
                                const Geometry& geometry, const SceneGIMaterialRecord& extra,
                                const RenderMaterialResourceData& asset)
        {
            const uint32 allowed = static_cast<uint32>(Flag::HasBaseColorTexture |
                Flag::HasNormalTexture | Flag::HasMetallicRoughnessTexture | Flag::HasEmissiveTexture |
                Flag::ShadowCaster | Flag::DisableShadowReception);
            using Instance = RHIRayTracingInstanceFlags;
            const auto flags = static_cast<Instance>(record.instanceFlags);
            const auto& descriptor = asset.staticDescriptor;
            return record.renderMode == MaterialRenderMode::Opaque && record.instanceMask != 0u &&
                record.hitGroupIndex == 0u && record.maskedMetadataStatus == RayTracingMaskedMetadataStatus::NotMasked &&
                (flags == Instance::ForceOpaque ||
                 flags == (Instance::ForceOpaque | Instance::TriangleFrontCounterClockwise)) &&
                !(geometry.flags & static_cast<uint32>(RayTracingInstanceAlphaMetadataFlags::AlphaTestEnabled)) &&
                descriptor.shadingModel == MaterialShadingModel::StandardLit &&
                descriptor.blendMode == MaterialBlendMode::Opaque && descriptor.cullMode == MaterialCullMode::Back &&
                descriptor.domain == MaterialDomain::Surface &&
                asset.sourceData.alphaMode == MaterialSourceAlphaMode::Opaque && !asset.sourceData.doubleSided &&
                material.sourceMaterialValid == 1u && material.shadingModel == 0u && material.workflow == 0u &&
                !(material.flags & ~allowed) && !(material.sourceTextureFlags & ~31u) &&
                material.clearcoatAndTransmission.x == 0.0f && material.clearcoatAndTransmission.w == 0.0f &&
                extra.transport.header == std::array<uint32, 4>{1u, 0u, 0u, 0u};
        }

        inline bool PlainDraw(const RenderDrawItem& draw)
        {
            const auto& key = draw.packet.pipelineKey;
            const auto unsupported = RenderDrawFlags::Skinned | RenderDrawFlags::Masked |
                RenderDrawFlags::Transparent | RenderDrawFlags::MissingMaterial;
            return draw.renderMode == MaterialRenderMode::Opaque && key.materialPolicyValid &&
                key.surfacePathEligibility == SurfacePathEligibility::DeferredOpaque &&
                key.materialVariant == MaterialPipelineVariant::Opaque && key.cullMode == MaterialCullMode::Back &&
                key.shadingModel == MaterialShadingModel::StandardLit && key.blendMode == MaterialBlendMode::Opaque &&
                key.topology == MeshUploadPrimitiveTopology::Triangles && !key.skinned && !key.materialTransport &&
                !(static_cast<uint32>(draw.packet.flags) & static_cast<uint32>(unsupported));
        }

        // Called after BuildSceneGIMaterials has verified source coefficients,
        // texture residency, geometry streams and exact committed revisions.
        [[nodiscard]] inline bool Build(const RenderPassRecordContext& context, const RenderResourceRegistry& registry,
            const RayTracingTLASStructuralSignature& topology, std::span<const Material> materials,
            std::span<const Geometry> geometry, std::span<const SceneGIMaterialRecord> supplement,
            uint32 slotCount, std::vector<Slot>& out, std::string& error)
        try
        {
            const auto fail = [&](const char* message) { error = message; return false; };
            constexpr auto maxSlots = (std::numeric_limits<uint32>::max)() / sizeof(Slot) -
                                      2u * InterfaceBounds::RVX_CAPACITY;
            if (!context.renderScene || !slotCount || slotCount > maxSlots ||
                topology.instanceCount != materials.size() || topology.records.size() != materials.size() ||
                geometry.size() != materials.size() || supplement.size() != materials.size())
                return fail("Screen GI has inconsistent scene or table dimensions");
            const auto& scene = *context.renderScene;
            std::vector<Slot> slots(slotCount);
            std::vector<uint8> visible(slotCount);
            std::unordered_map<SurfaceKey, uint32, SurfaceHash> surfaces;
            surfaces.reserve(materials.size());
            InterfaceBounds interfaces;
            bool blocked = !context.opaqueDrawItems || !context.maskedDrawItems || !context.transparentDrawItems ||
                           (context.opaqueGPUDriven.recordedState && !context.preparedDraws);
            for (uint32 i = 0; i < materials.size(); ++i)
            {
                const auto& record = topology.records[i];
                const auto& m = materials[i];
                const auto& extra = supplement[i];
                const RenderResourceHandle handle{m.materialIdHigh, m.materialIdLow};
                const auto* mesh = registry.ResolveMesh(record.mesh);
                const auto* asset = registry.ResolveMaterial(handle);
                const auto* object = scene.FindObject(record.entityId);
                if (!handle.IsValid() || record.materialId != SceneGIMaterialDetail::Pack(handle) ||
                    !mesh || !asset || !object || object->mesh != record.mesh ||
                    !record.materialContentRevision || !record.meshContentRevision ||
                    record.materialContentRevision != registry.GetContentRevision(handle) ||
                    record.meshContentRevision != registry.GetContentRevision(record.mesh) ||
                    record.materialFlags != m.flags || record.materialWorkflow != m.workflow ||
                    extra.magic != 0x53474d31u || extra.sourceFlags != m.sourceTextureFlags)
                    return fail("Screen GI material, mesh or instance identity mismatch");
                const bool transmissive = record.renderMode == MaterialRenderMode::Transparent ||
                    (m.flags & static_cast<uint32>(Flag::Transparent)) != 0u ||
                    m.shadingModel == static_cast<uint32>(MaterialShadingModel::ThinTransmission) ||
                    m.clearcoatAndTransmission.w != 0.0f || (m.sourceTextureFlags & 0xc0u) != 0u ||
                    (extra.transport.header[1] & RVX_MATERIAL_TRANSPORT_SOLID) != 0u;
                if (transmissive && !blocked)
                    blocked = (record.geometryClassification != RayTracingGeometryClassification::Static &&
                               record.geometryClassification != RayTracingGeometryClassification::Rigid) ||
                              !interfaces.Cover(*object, registry, context.view);
                if (handle.slot >= slotCount) continue; // RT includes offscreen assets.
                if (!surfaces.emplace(SurfaceKey{record.entityId, record.submeshIndex}, i).second)
                    return fail("Screen GI has duplicate TLAS surface identities");
                auto& slot = slots[handle.slot];
                if (!slot.slot)
                    slot = {i, handle.slot, handle.generation, 1u};
                if (slot.generation != handle.generation)
                    return fail("Screen GI slot has multiple generations");
                // An ineligible instance poisons this slot regardless of row
                // order. Per-object shadow reception is decoded from GBuffer2.
                if (transmissive || !PlainOpaque(record, m, geometry[i], extra, *asset) ||
                    !Stationary(*object, record, *mesh, context.view, m.sourceTextureFlags))
                    slot.eligible = 0;
            }

            // TLAS admission and view culling can each omit interfaces. Scan
            // both the retained scene and the independent transparent draws.
            const auto exclude = [&](RenderResourceHandle material)
            {
                if (material.slot < slotCount) slots[material.slot].eligible = 0;
            };
            for (const auto& object : scene.GetObjects())
            {
                if (blocked) break;
                if (!object.drawable) continue;
                bool transparent = false;
                for (const auto& batch : object.meshBatches)
                {
                    if (batch.materialMode != MaterialRenderMode::Transparent &&
                        !HasRenderBatchFlag(batch.flags, RenderBatchFlags::Transparent)) continue;
                    transparent = true;
                    exclude(batch.material);
                    if (batch.objectId != object.entityId || batch.mesh != object.mesh ||
                        HasRenderBatchFlag(batch.flags, RenderBatchFlags::Skinned))
                        blocked = true;
                }
                for (size_t i = 0; i < object.materialModes.size(); ++i)
                {
                    if (object.materialModes[i] != MaterialRenderMode::Transparent) continue;
                    transparent = true;
                    exclude(i < object.meshBatches.size() ? object.meshBatches[i].material : object.material);
                }
                if (transparent && !blocked)
                    blocked = !interfaces.Cover(object, registry, context.view);
            }
            if (!blocked)
            {
                for (const auto& draw : *context.transparentDrawItems)
                {
                    const auto& packet = draw.packet;
                    if (draw.objectIndex >= scene.GetObjectCount() || packet.pipelineKey.skinned ||
                        (static_cast<uint32>(packet.flags) & static_cast<uint32>(RenderDrawFlags::Skinned)))
                    {
                        blocked = true;
                        break;
                    }
                    const auto& object = scene.GetObject(draw.objectIndex);
                    if (object.entityId != packet.objectId || object.mesh != draw.mesh ||
                        packet.geometryKey.mesh != draw.mesh || packet.materialKey.material != draw.material ||
                        !interfaces.Cover(object, registry, context.view))
                    {
                        blocked = true;
                        break;
                    }
                    exclude(draw.material);
                }
            }

            const auto inspect = [&](const std::vector<RenderDrawItem>& draws, bool masked)
            {
                for (const auto& draw : draws)
                {
                    const auto& packet = draw.packet;
                    if (draw.objectIndex >= scene.GetObjectCount() || !draw.material.IsValid() ||
                        packet.objectId != scene.GetObject(draw.objectIndex).entityId ||
                        packet.materialKey.material != draw.material || packet.geometryKey.mesh != draw.mesh ||
                        packet.submeshIndex != draw.submeshIndex || packet.geometryKey.submeshIndex != draw.submeshIndex)
                        return fail("Screen GI draw packet identity mismatch");
                    if (draw.material.slot >= slotCount) continue;
                    auto& slot = slots[draw.material.slot];
                    if (slot.slot && slot.generation != draw.material.generation)
                        return fail("Screen GI draw references a stale material generation");
                    const auto found = surfaces.find({packet.objectId, draw.submeshIndex});
                    if (found == surfaces.end())
                    {
                        // Raster may contain a skinned draw omitted from RT.
                        slot.eligible = 0;
                        continue;
                    }
                    const auto& record = topology.records[found->second];
                    if (record.mesh != draw.mesh || record.materialId != SceneGIMaterialDetail::Pack(draw.material))
                        return fail("Screen GI draw and TLAS surface disagree");
                    visible[draw.material.slot] = 1;
                    if (masked || !PlainDraw(draw)) slot.eligible = 0;
                }
                return true;
            };
            if (context.opaqueDrawItems && !inspect(*context.opaqueDrawItems, false)) return false;
            if (context.maskedDrawItems && !inspect(*context.maskedDrawItems, true)) return false;
            if (context.opaqueGPUDriven.recordedState && context.preparedDraws &&
                (!inspect(context.preparedDraws->coarseOpaqueDrawItems, false) ||
                 !inspect(context.preparedDraws->coarseMaskedDrawItems, true)))
                return false;
            uint32 eligible = 0;
            for (uint32 i = 1; i < slotCount; ++i)
            {
                if (blocked || !visible[i] || !slots[i].eligible)
                    slots[i] = {};
                else
                    ++eligible;
            }
            slots[0] = {0x53434e32u, eligible, blocked ? 1u : 0u, slotCount};
            if (!blocked)
            {
                const auto pack = [](const Vec3& v)
                {
                    return Slot{std::bit_cast<uint32>(v.x), std::bit_cast<uint32>(v.y),
                                std::bit_cast<uint32>(v.z), 0u};
                };
                slots.reserve(slotCount + 2u * interfaces.Boxes().size());
                for (const auto& box : interfaces.Boxes())
                {
                    slots.push_back(pack(box.GetMin()));
                    slots.push_back(pack(box.GetMax()));
                }
            }
            out.swap(slots);
            error.clear();
            return true;
        }
        catch (const std::bad_alloc&)
        {
            error = "No slot memory";
            return false;
        }
        catch (const std::length_error&)
        {
            error = "Slot overflow";
            return false;
        }
    }

    [[nodiscard]] inline bool BuildSlots(const RenderPassRecordContext& context, const RenderResourceRegistry& registry,
        const RayTracingSceneManager& scene, std::span<const SceneGIMaterialRecord> supplement,
        uint32 slotCount, std::vector<Slot>& out, std::string& error)
    {
        return Detail::Build(context, registry, scene.GetPreparedTLASStructuralSignature(), scene.GetMaterialRecords(),
                             scene.GetGeometryRecords(), supplement, slotCount, out, error);
    }
}
