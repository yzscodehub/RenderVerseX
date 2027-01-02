#pragma once

#include "Render/Material/MaterialGPUEncoding.h"
#include "Render/RayTracing/RayTracingScene.h"
#include "Render/RayTracing/RayTracingSceneManager.h"
#include "Resources/RenderResourceRegistry.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <new>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace RVX
{
    /** Additional t17 data in TLAS InstanceID order. The t8 ABI stays unchanged. */
    struct alignas(16) SceneGIMaterialRecord
    {
        uint32 magic = 0x53474D31u;
        uint32 sourceFlags = 0;
        uint32 coatNormalEncoding = 0;
        float32 occlusionStrength = 1.0f;
        std::array<uint32, 8> textureIndices{
            RVX_INVALID_INDEX, RVX_INVALID_INDEX, RVX_INVALID_INDEX, RVX_INVALID_INDEX,
            RVX_INVALID_INDEX, RVX_INVALID_INDEX, RVX_INVALID_INDEX, RVX_INVALID_INDEX};
        std::array<RayTracingInstanceTextureSamplingMetadata, 8> sampling{};
        MaterialTransportGPUParameters transport{};
    };

    static_assert(std::is_trivially_copyable_v<SceneGIMaterialRecord>);
    static_assert(offsetof(SceneGIMaterialRecord, magic) == 0);
    static_assert(offsetof(SceneGIMaterialRecord, sourceFlags) == 4);
    static_assert(offsetof(SceneGIMaterialRecord, coatNormalEncoding) == 8);
    static_assert(offsetof(SceneGIMaterialRecord, occlusionStrength) == 12);
    static_assert(offsetof(SceneGIMaterialRecord, textureIndices) == 16);
    static_assert(offsetof(SceneGIMaterialRecord, sampling) == 48);
    static_assert(offsetof(SceneGIMaterialRecord, transport) == 304);
    static_assert(sizeof(SceneGIMaterialRecord) == 400);

    namespace SceneGIMaterialDetail
    {
        using Slot = MaterialUploadTextureSlot;
        using Binding = MaterialUploadTextureBinding;
        using Sampling = RayTracingInstanceTextureSamplingMetadata;
        using Material = RayTracingInstanceMaterialMetadata;
        using Geometry = RayTracingInstanceAlphaMetadata;
        using Attribute = RayTracingInstanceAlphaMetadataFlags;
        using Flag = RayTracingMaterialMetadataFlags;
        inline constexpr uint32 RVX_CAPACITY = 640;

        inline uint64 Pack(RenderResourceHandle handle) noexcept
        {
            return (uint64{handle.slot} << 32u) | handle.generation;
        }

        inline Sampling Sample(const Binding& binding) noexcept
        {
            // Same level-zero address and magnification policy as the TLAS builder.
            using Wrap = MaterialUploadWrapMode;
            const auto mode = [](Wrap wrap, uint32 axis)
            {
                if (wrap == Wrap::MirrorRepeat)
                    return 8u << axis;
                return wrap == Wrap::Repeat ? 0u : 1u << axis;
            };
            const uint32 flags = mode(binding.wrapS, 0) | mode(binding.wrapT, 1) |
                (binding.magFilter == MaterialUploadFilterMode::Nearest ? 4u : 0u);
            return {binding.offset, binding.scale, binding.rotation, static_cast<uint32>(binding.uvSet), flags, 0};
        }

        inline bool Equal(const Sampling& a, const Sampling& b) noexcept
        {
            return a.uvOffset == b.uvOffset && a.uvScale == b.uvScale && a.uvRotation == b.uvRotation &&
                   a.uvSet == b.uvSet && a.samplerFlags == b.samplerFlags && a.reserved == b.reserved;
        }

        inline bool ValidGeometry(const Geometry& g, const MaterialSourceData& source)
        {
            const auto has = [&](Attribute flag) { return HasFlag(static_cast<Attribute>(g.flags), flag); };
            const auto buffer = [&](Attribute flag, uint32 index, bool required)
            {
                return has(flag) ? index < RVX_CAPACITY : (!required && index == RVX_INVALID_INDEX);
            };
            constexpr uint32 tangentMaps = (1u << static_cast<uint32>(Slot::Normal)) |
                                           (1u << static_cast<uint32>(Slot::ClearcoatNormal));
            constexpr uint32 directional = RVX_MATERIAL_TRANSPORT_ANISOTROPY | RVX_MATERIAL_TRANSPORT_FIBER;
            const bool tangent = (source.textureFlags & tangentMaps) || (source.transport.flags & directional);
            const bool masked = source.alphaMode == MaterialSourceAlphaMode::Mask;
            const bool maskTexture = masked && (source.textureFlags & 1u);
            const bool wide = has(Attribute::IndexFormatUInt32);
            return !(g.flags & ~0x1ffu) && g.reserved2 == 0 && g.baseColorUVSet <= 1 &&
                wide != has(Attribute::IndexFormatUInt16) &&
                g.indexElementOffset <= RVX_INVALID_INDEX / (wide ? 4u : 2u) - 3u &&
                g.baseVertex < RVX_INVALID_INDEX / (tangent ? 16u : 12u) &&
                buffer(Attribute::HasIndexBuffer, g.indexBufferTableIndex, true) &&
                buffer(Attribute::HasNormalBuffer, g.normalBufferTableIndex, true) &&
                buffer(Attribute::HasUVBuffer, g.uvBufferTableIndex, source.textureFlags != 0) &&
                buffer(Attribute::HasTangentBuffer, g.tangentBufferTableIndex, tangent) &&
                has(Attribute::AlphaTestEnabled) == masked &&
                has(Attribute::HasBaseColorTexture) == maskTexture &&
                has(Attribute::HasResolvedBaseColorTexture) == maskTexture &&
                (maskTexture ? g.baseColorTextureTableIndex < RVX_CAPACITY :
                               g.baseColorTextureTableIndex == RVX_INVALID_INDEX &&
                               g.baseColorTextureIdLow == 0 && g.baseColorTextureIdHigh == 0) &&
                (!masked || (g.alphaCutoff == source.alphaCutoff && g.baseColorAlpha == source.baseColorFactor.a));
        }

        inline bool MatchSource(const Material& m, const RenderMaterialResourceData& material)
        {
            const auto& s = material.sourceData;
            const auto& d = material.staticDescriptor;
            const bool unlit = d.shadingModel == MaterialShadingModel::Unlit;
            const bool thin = d.shadingModel == MaterialShadingModel::ThinTransmission;
            // Only straight StandardLit AlphaBlend uses stochastic coverage in
            // SceneGI AnyHit. It has no transmission lobe. ThinTransmission
            // follows the explicit interface-throughput path instead.
            const bool transparent = s.alphaMode == MaterialSourceAlphaMode::Blend;
            if ((!thin && !unlit && d.shadingModel != MaterialShadingModel::StandardLit) ||
                (s.workflow != (unlit ? MaterialSourceWorkflow::Unlit : MaterialSourceWorkflow::MetallicRoughness)) ||
                (transparent && (unlit || d.blendMode != MaterialBlendMode::AlphaBlend ||
                                 d.translucencyPhase != MaterialTranslucencyPhase::Standard)) ||
                (thin && !transparent) || (!thin && (s.transmission != 0 || (s.textureFlags & 0xc0u))) ||
                (s.textureFlags & ~0x1fdfu) || m.sourceTextureFlags != s.textureFlags ||
                m.sourceMaterialValid != 1 || m.shadingModel != static_cast<uint32>(d.shadingModel) ||
                m.workflow != static_cast<uint32>(s.workflow))
                return false;
            Flag flags = Flag::None;
            if (s.alphaMode == MaterialSourceAlphaMode::Mask) flags |= Flag::AlphaTest;
            if (transparent) flags |= Flag::Transparent;
            if (unlit) flags |= Flag::Unlit;
            if (s.doubleSided) flags |= Flag::DoubleSided;
            if (s.textureFlags & 1u) flags |= Flag::HasBaseColorTexture;
            if (s.textureFlags & 2u) flags |= Flag::HasNormalTexture;
            if (s.textureFlags & 4u) flags |= Flag::HasMetallicRoughnessTexture;
            if (s.textureFlags & 16u) flags |= Flag::HasEmissiveTexture;
            // Casting and reception are independent per-instance policies.
            const auto instanceFlags = Flag::ShadowCaster | Flag::DisableShadowReception;
            return (m.flags & ~static_cast<uint32>(instanceFlags)) == static_cast<uint32>(flags) &&
                m.baseColorFactor == s.baseColorFactor && m.emissiveFactor == Vec4(s.emissiveColor, s.emissiveStrength) &&
                m.materialFactors == Vec4(s.metallicFactor, s.roughnessFactor, s.alphaCutoff, s.normalScale) &&
                m.specularColorAndFactor == Vec4(s.specularColor, s.specularFactor) &&
                m.clearcoatAndTransmission == Vec4(s.clearcoatFactor, s.clearcoatRoughness,
                                                   s.clearcoatNormalScale, s.transmission) &&
                m.volumeParameters == Vec4(s.indexOfRefraction, s.thickness, s.attenuationDistance, 0.0f) &&
                m.attenuationColor == Vec4(s.attenuationColor, 0.0f);
        }

        inline bool TextureReady(const RenderResourceRegistry& registry, const Binding& binding,
                                 MaterialNormalMapEncoding& encoding)
        {
            const auto* texture = registry.ResolveTexture(binding.texture);
            const auto revision = registry.GetContentRevision(binding.texture);
            if (!texture || !texture->texture || !revision || binding.isDefaultFallback ||
                !registry.GetExactAssetId(binding.texture).IsValid() ||
                registry.QueryStatus(binding.texture).committedContentRevision != revision ||
                !texture->accessSnapshot.subresourceOverrides.empty() ||
                texture->accessSnapshot.uniformAccess.contentValidity != RHIContentValidity::Valid)
                return false;
            const auto& image = *texture->texture;
            const auto format = image.GetFormat();
            const bool color = binding.slot == Slot::BaseColor || binding.slot == Slot::SpecularColor ||
                               binding.slot == Slot::Emissive;
            encoding = GetMaterialNormalMapEncoding(format);
            return image.GetDimension() == RHITextureDimension::Texture2D && image.GetArraySize() == 1 &&
                image.GetDepth() == 1 && image.GetMipLevels() > 0 && image.GetSampleCount() == RHISampleCount::Count1 &&
                image.GetWidth() > 0 && image.GetWidth() <= 1048576u &&
                image.GetHeight() > 0 && image.GetHeight() <= 1048576u &&
                HasFlag(image.GetUsage(), RHITextureUsage::ShaderResource) &&
                format != RHIFormat::Unknown && !IsDepthFormat(format) && IsSRGBFormat(format) == color;
        }

        struct Tables
        {
            std::vector<uint64> ids;
            std::unordered_map<uint64, uint32> indices;
            std::array<bool, RVX_CAPACITY> used{};
            size_t baseCount = 0;

            bool Bind(const RenderResourceRegistry& registry, RenderResourceHandle handle,
                      const RenderMaterialResourceData& data, const Material& m, const Geometry& g,
                      SceneGIMaterialRecord& record)
            {
                constexpr size_t slotsCount = RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
                const auto* dependencies = registry.GetDependencies(handle);
                if (!dependencies || dependencies->size() > data.textureBindings.size() ||
                    data.textureBindings.size() > slotsCount)
                    return false;
                std::array<const Binding*, slotsCount> slots{};
                std::array<bool, slotsCount> referenced{};
                uint32 observed = 0;
                for (const auto& b : data.textureBindings)
                {
                    const auto slot = static_cast<uint32>(b.slot);
                    const auto it = std::find(dependencies->begin(), dependencies->end(), b.texture);
                    if (slot >= slots.size() || slots[slot] || b.uvSet != static_cast<int32>(g.baseColorUVSet) ||
                        it == dependencies->end())
                        return false;
                    referenced[static_cast<size_t>(it - dependencies->begin())] = true;
                    slots[slot] = &b;
                    observed |= 1u << slot;
                }
                if (observed != m.sourceTextureFlags ||
                    std::count(referenced.begin(), referenced.end(), true) !=
                        static_cast<std::ptrdiff_t>(dependencies->size()))
                    return false;
                const auto base = [&](Slot slot, uint32 index, const Sampling& sampling)
                {
                    const auto* binding = slots[static_cast<uint32>(slot)];
                    if (!binding)
                        return index == RVX_INVALID_INDEX && Equal(sampling, Sampling{}) &&
                            (slot != Slot::Normal || m.normalMapEncoding == MaterialNormalMapEncoding::RGBUnorm);
                    MaterialNormalMapEncoding encoding{};
                    if (index >= baseCount || ids[index] != Pack(binding->texture) ||
                        !TextureReady(registry, *binding, encoding) || !Equal(sampling, Sample(*binding)) ||
                        (slot == Slot::Normal && encoding != m.normalMapEncoding))
                        return false;
                    used[index] = true;
                    if (slot != Slot::BaseColor || !HasRayTracingMaterialFlag(m.flags, Flag::AlphaTest))
                        return true;
                    // The alpha-only texture table has its own indices.
                    return g.baseColorTextureIdLow == binding->texture.generation &&
                        g.baseColorTextureIdHigh == binding->texture.slot &&
                        g.baseColorSamplerFlags == sampling.samplerFlags && g.baseColorUVOffset == sampling.uvOffset &&
                        g.baseColorUVScale == sampling.uvScale && g.baseColorUVRotation == sampling.uvRotation;
                };
                if (!base(Slot::BaseColor, m.baseColorTextureTableIndex, m.baseColorTextureSampling) ||
                    !base(Slot::MetallicRoughness, m.metallicRoughnessTextureTableIndex, m.metallicRoughnessTextureSampling) ||
                    !base(Slot::Normal, m.normalTextureTableIndex, m.normalTextureSampling) ||
                    !base(Slot::Emissive, m.emissiveTextureTableIndex, m.emissiveTextureSampling))
                    return false;

                constexpr std::array extra{Slot::Occlusion, Slot::Transmission, Slot::Thickness, Slot::Specular,
                    Slot::SpecularColor, Slot::Clearcoat, Slot::ClearcoatRoughness, Slot::ClearcoatNormal};
                for (size_t i = 0; i < extra.size(); ++i)
                {
                    const auto* binding = slots[static_cast<uint32>(extra[i])];
                    if (!binding)
                        continue;
                    MaterialNormalMapEncoding encoding{};
                    if (!TextureReady(registry, *binding, encoding))
                        return false;
                    const uint64 id = Pack(binding->texture);
                    const auto [entry, inserted] = indices.try_emplace(id, static_cast<uint32>(ids.size()));
                    if (inserted)
                    {
                        if (ids.size() == RVX_CAPACITY)
                            return false;
                        ids.push_back(id);
                    }
                    record.textureIndices[i] = entry->second;
                    record.sampling[i] = Sample(*binding);
                    if (extra[i] == Slot::ClearcoatNormal)
                        record.coatNormalEncoding = static_cast<uint32>(encoding);
                }
                return true;
            }
        };

        inline bool Build(const RenderResourceRegistry& registry, std::span<const Material> materials,
                          std::span<const Geometry> geometry, std::vector<uint64>& textureIds,
                          std::vector<SceneGIMaterialRecord>& supplement, std::string& error,
                          const std::span<const uint64>* revisions)
        try
        {
            if (materials.empty() || materials.size() != geometry.size() ||
                (revisions && revisions->size() != materials.size()) || textureIds.size() > RVX_CAPACITY ||
                materials.size() > (1u << 24u))
            {
                error = "Scene GI input table dimensions are invalid";
                return false;
            }
            Tables tables;
            tables.ids = textureIds;
            tables.baseCount = textureIds.size();
            for (uint32 i = 0; i < textureIds.size(); ++i)
            {
                if (!tables.indices.emplace(textureIds[i], i).second)
                {
                    error = "Scene GI base texture table has duplicate identities";
                    return false;
                }
            }
            std::vector<SceneGIMaterialRecord> output(materials.size());
            for (size_t i = 0; i < materials.size(); ++i)
            {
                const auto& m = materials[i];
                const RenderResourceHandle handle{m.materialIdHigh, m.materialIdLow};
                const auto* data = registry.ResolveMaterial(handle);
                const auto revision = registry.GetContentRevision(handle);
                const auto reject = [&](const char* detail)
                {
                    error = "Scene GI instance " + std::to_string(i) + ": " + detail;
                    return false;
                };
                if (!data || !data->metadataValid || !revision || !registry.GetExactAssetId(handle).IsValid() ||
                    registry.QueryStatus(handle).committedContentRevision != revision ||
                    (revisions && (*revisions)[i] != revision))
                    return reject("stale or missing material");
                if (!MatchSource(m, *data))
                    return reject("unsupported or inconsistent base record");
                if (!ValidGeometry(geometry[i], data->sourceData))
                    return reject("incomplete or invalid hit attributes");
                auto& record = output[i];
                record.sourceFlags = m.sourceTextureFlags;
                record.occlusionStrength = data->sourceData.occlusionStrength;
                record.transport = EncodeMaterialTransportParameters(data->sourceData);
                if (!tables.Bind(registry, handle, *data, m, geometry[i], record))
                    return reject("texture binding, sampling, residency or table capacity mismatch");
            }
            if (std::find(tables.used.begin(), tables.used.begin() + tables.baseCount, false) !=
                tables.used.begin() + tables.baseCount)
            {
                error = "Scene GI base texture table contains unreferenced handles";
                return false;
            }
            error.clear();
            textureIds.swap(tables.ids);
            supplement.swap(output);
            return true;
        }
        catch (const std::bad_alloc&)
        {
            error = "Scene GI could not allocate material tables";
            return false;
        }
    }

    [[nodiscard]] inline bool BuildSceneGIMaterials(
        const RenderResourceRegistry& registry, std::span<const RayTracingInstanceMaterialMetadata> materials,
        std::span<const RayTracingInstanceAlphaMetadata> geometry, std::vector<uint64>& textureIds,
        std::vector<SceneGIMaterialRecord>& supplement, std::string& error)
    {
        return SceneGIMaterialDetail::Build(registry, materials, geometry, textureIds, supplement, error, nullptr);
    }

    [[nodiscard]] inline bool BuildSceneGIMaterials(
        const RenderResourceRegistry& registry, std::span<const RayTracingInstanceMaterialMetadata> materials,
        std::span<const RayTracingInstanceAlphaMetadata> geometry, std::vector<uint64>& textureIds,
        std::vector<SceneGIMaterialRecord>& supplement, std::string& error, std::span<const uint64> expectedRevisions)
    {
        return SceneGIMaterialDetail::Build(registry, materials, geometry, textureIds, supplement, error, &expectedRevisions);
    }
}
