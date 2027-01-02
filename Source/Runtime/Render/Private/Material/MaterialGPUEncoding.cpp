/**
 * @file MaterialGPUEncoding.cpp
 * @brief Shared CPU-to-GPU encoding for the fixed material constants ABI.
 */

#include "Render/Material/MaterialGPUEncoding.h"

#include <algorithm>
#include <cmath>

namespace RVX
{
    namespace
    {
        MaterialGPUShadingModel ToGPUShadingModel(
            MaterialShadingModel shadingModel) noexcept
        {
            switch (shadingModel)
            {
                case MaterialShadingModel::ToonLit:
                    return MaterialGPUShadingModel::ToonLit;
                case MaterialShadingModel::Unlit:
                    return MaterialGPUShadingModel::Unlit;
                case MaterialShadingModel::ThinTransmission:
                    return MaterialGPUShadingModel::ThinTransmission;
                case MaterialShadingModel::StandardLit:
                default:
                    return MaterialGPUShadingModel::StandardLit;
            }
        }

        MaterialGPUBlendMode ToGPUBlendMode(
            MaterialBlendMode blendMode) noexcept
        {
            switch (blendMode)
            {
                case MaterialBlendMode::Masked:
                    return MaterialGPUBlendMode::Masked;
                case MaterialBlendMode::AlphaBlend:
                    return MaterialGPUBlendMode::AlphaBlend;
                case MaterialBlendMode::Premultiplied:
                    return MaterialGPUBlendMode::Premultiplied;
                case MaterialBlendMode::Additive:
                    return MaterialGPUBlendMode::Additive;
                case MaterialBlendMode::Opaque:
                default:
                    return MaterialGPUBlendMode::Opaque;
            }
        }
    } // namespace

    MaterialGPUConstants EncodeMaterialGPUConstants(
        const MaterialSourceData& sourceData,
        std::span<const MaterialUploadTextureBinding> textureBindings) noexcept
    {
        return EncodeMaterialGPUConstants(
            MaterialStaticDescriptor{}, sourceData, textureBindings, 0);
    }

    MaterialGPUConstants EncodeMaterialGPUConstants(
        const MaterialStaticDescriptor& staticDescriptor,
        const MaterialSourceData& sourceData,
        std::span<const MaterialUploadTextureBinding> textureBindings,
        uint32 materialTableIndex) noexcept
    {
        MaterialGPUConstants constants;
        constants.baseColorFactor = sourceData.baseColorFactor;
        constants.metallicFactor = sourceData.metallicFactor;
        constants.roughnessFactor = sourceData.roughnessFactor;
        constants.normalScale = sourceData.normalScale;
        constants.occlusionStrength = sourceData.occlusionStrength;
        constants.emissiveColor = sourceData.emissiveColor;
        constants.emissiveStrength = sourceData.emissiveStrength;
        constants.specularColorFactor = {
            sourceData.specularColor.x,
            sourceData.specularColor.y,
            sourceData.specularColor.z,
            sourceData.specularFactor};
        constants.clearcoatParams = {
            sourceData.clearcoatFactor,
            sourceData.clearcoatRoughness,
            sourceData.clearcoatNormalScale,
            0.0f};
        constants.textureFlags = sourceData.textureFlags;
        constants.alphaCutoff = sourceData.alphaCutoff;
        constants.doubleSided = sourceData.doubleSided ? 1U : 0U;
        constants.shadingModel = static_cast<uint32>(
            ToGPUShadingModel(staticDescriptor.shadingModel));
        constants.materialTableIndex = materialTableIndex;
        constants.blendMode = static_cast<uint32>(
            ToGPUBlendMode(staticDescriptor.blendMode));
        constants.toonBands = sourceData.toonBands;
        constants.toonSpecularThreshold = sourceData.toonSpecularThreshold;
        constants.toonRimStrength = sourceData.toonRimStrength;
        constants.toonOutlineWidth = sourceData.toonOutlineWidth;
        constants.toonShadowTint = {
            sourceData.toonShadowTint.x,
            sourceData.toonShadowTint.y,
            sourceData.toonShadowTint.z,
            0.0f};
        constants.thinTransmissionParams = {
            sourceData.transmission,
            sourceData.indexOfRefraction,
            sourceData.thickness,
            sourceData.attenuationDistance};
        constants.attenuationColor = {
            sourceData.attenuationColor.x,
            sourceData.attenuationColor.y,
            sourceData.attenuationColor.z,
            0.0f};

        switch (sourceData.alphaMode)
        {
            case MaterialSourceAlphaMode::Mask:
                constants.alphaMode = static_cast<uint32>(MaterialGPUAlphaMode::Mask);
                break;
            case MaterialSourceAlphaMode::Blend:
                constants.alphaMode = static_cast<uint32>(MaterialGPUAlphaMode::Blend);
                break;
            case MaterialSourceAlphaMode::Opaque:
            default:
                constants.alphaMode = static_cast<uint32>(MaterialGPUAlphaMode::Opaque);
                break;
        }

        switch (sourceData.workflow)
        {
            case MaterialSourceWorkflow::SpecularGlossiness:
                constants.workflow =
                    static_cast<uint32>(MaterialGPUWorkflow::SpecularGlossiness);
                break;
            case MaterialSourceWorkflow::Unlit:
                constants.workflow = static_cast<uint32>(MaterialGPUWorkflow::Unlit);
                break;
            case MaterialSourceWorkflow::MetallicRoughness:
            default:
                constants.workflow =
                    static_cast<uint32>(MaterialGPUWorkflow::MetallicRoughness);
                break;
        }

        for (const MaterialUploadTextureBinding& binding : textureBindings)
        {
            const uint32 slot = static_cast<uint32>(binding.slot);
            if (slot >= constants.uvTransforms.size() || binding.uvSet < 0 ||
                binding.uvSet > 1)
            {
                continue;
            }

            MaterialGPUUVTransform& transform = constants.uvTransforms[slot];
            transform.scaleOffset = {
                binding.scale.x,
                binding.scale.y,
                binding.offset.x,
                binding.offset.y};
            transform.rotationUVSet = {
                std::cos(binding.rotation),
                std::sin(binding.rotation),
                static_cast<float32>(binding.uvSet),
                0.0f};
        }

        return constants;
    }

    MaterialTransportGPUParameters EncodeMaterialTransportParameters(
        const MaterialSourceData& source) noexcept
    {
        const auto& p = source.transport;
        MaterialTransportGPUParameters gpu;
        gpu.header[1] = p.flags;
        gpu.grain = {p.anisotropyStrength, std::remainder(p.anisotropyRotation, 6.283185307179586f),
                     p.longitudinalRoughness, p.azimuthalRoughness};
        gpu.sheen = Vec4(p.sheenColor, p.sheenRoughness);
        gpu.leaf = Vec4(p.leafColor, p.leafWeight);
        gpu.subsurface = Vec4(p.meanFreePathMeters, p.subsurfaceWeight);
        gpu.fiber = Vec4(p.fiberAbsorption, 0.0f);
        return gpu;
    }

    bool IsUsableSolidBox(const MaterialSolidBoxGPUParameters& box) noexcept
    {
        const auto finite = [](const Vec4& v)
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
        };
        const auto& lo = box.minimumVersion;
        const auto& hi = box.maximumOrientation;
        if (!finite(lo) || !finite(hi) || lo.w != 1.0f || std::abs(hi.w) != 1.0f ||
            !finite(hi - lo) || lo.x >= hi.x || lo.y >= hi.y || lo.z >= hi.z)
            return false;

        // Match RVXTraceSolidBox on the inverse rows. Normalizing only the
        // original columns can miss a numerically singular inverse basis.
        Vec3 unit[3]{};
        for (int i = 0; i < 3; ++i)
        {
            const auto& row = box.worldToLocal[i];
            if (!finite(row))
                return false;
            const Vec3 magnitude = glm::abs(Vec3(row));
            const auto scale = (std::max)({magnitude.x, magnitude.y, magnitude.z});
            if (!(scale > 0.0f))
                return false;
            unit[i] = glm::normalize(Vec3(row) / scale);
        }
        return hi.w * glm::dot(unit[0], glm::cross(unit[1], unit[2])) > 1.0e-6f;
    }

    bool EncodeMaterialSolidBox(const AABB& box, const Mat4& world, const Vec3& eye,
                                MaterialSolidBoxGPUParameters& output) noexcept
    {
        output = {};
        const auto finite = [](const Vec3& v)
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        };
        const Vec3 lo = box.GetMin(), hi = box.GetMax();
        if (!finite(lo) || !finite(hi) || !finite(eye) || !finite(hi - lo) ||
            lo.x >= hi.x || lo.y >= hi.y || lo.z >= hi.z)
            return false;
        for (int i = 0; i < 4; ++i)
        {
            if (!finite(Vec3(world[i])) || world[i].w != (i == 3 ? 1.0f : 0.0f))
                return false;
        }
        // Relative determinant rejects nearly coplanar bases without
        // rejecting a small uniform unit conversion.
        const Mat3 basis(world);
        const float32 determinant = glm::determinant(basis);
        const float32 scale = glm::length(basis[0]) * glm::length(basis[1]) * glm::length(basis[2]);
        if (!std::isfinite(determinant) || !std::isfinite(scale) || scale <= 0.0f ||
            std::abs(determinant) <= 1.0e-6f * scale)
            return false;
        const auto inverse = glm::inverse(world);
        const Vec3 localEye(inverse * Vec4(eye, 1.0f));
        if (!finite(localEye) ||
            (lo.x <= localEye.x && localEye.x <= hi.x &&
             lo.y <= localEye.y && localEye.y <= hi.y &&
             lo.z <= localEye.z && localEye.z <= hi.z))
            return false;
        const auto rows = glm::transpose(inverse);
        MaterialSolidBoxGPUParameters data;
        data.minimumVersion = Vec4(lo, 1.0f);
        data.maximumOrientation = Vec4(hi, determinant < 0.0f ? -1.0f : 1.0f);
        for (int i = 0; i < 3; ++i)
        {
            if (!finite(Vec3(rows[i])) || !std::isfinite(rows[i].w))
                return false;
            data.worldToLocal[i] = rows[i];
        }
        if (!IsUsableSolidBox(data))
            return false;
        output = data;
        return true;
    }

} // namespace RVX
