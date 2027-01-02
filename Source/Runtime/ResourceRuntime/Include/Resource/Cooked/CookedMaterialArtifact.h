#pragma once

/** @file CookedMaterialArtifact.h @brief Strict standalone cooked material contract */

#include "Core/Hash/SHA256.h"
#include "Core/Types.h"
#include "RenderContracts/RenderMaterial.h"
#include "Resource/Loader/TextureReference.h"

#include <span>
#include <string>
#include <vector>

namespace RVX::Resource
{
    inline constexpr std::string_view RVX_MATERIAL_ARTIFACT_MAGIC =
        "RVX_MATERIAL_ARTIFACT_V2";
    inline constexpr uint32 RVX_MATERIAL_ARTIFACT_SCHEMA_VERSION = 2;
    inline constexpr std::string_view RVX_MATERIAL_ARTIFACT_WRITER_ABI =
        "RVX_MATERIAL_ARTIFACT_WRITER_ABI_V2";

    // Existing products keep the V2 wire identity above. Only an explicitly
    // selected transport model introduces the additional block in V3.
    inline constexpr std::string_view RVX_MATERIAL_ARTIFACT_MAGIC_V3 =
        "RVX_MATERIAL_ARTIFACT_V3";
    inline constexpr uint32 RVX_MATERIAL_ARTIFACT_SCHEMA_VERSION_V3 = 3;
    inline constexpr std::string_view RVX_MATERIAL_ARTIFACT_WRITER_ABI_V3 =
        "RVX_MATERIAL_ARTIFACT_WRITER_ABI_V3";
    inline constexpr uint32 RVX_MATERIAL_TRANSPORT_BLOCK_VERSION = 1;
    // Flags and 19 binary32 scalars, excluding the version/length/layout header.
    inline constexpr uint32 RVX_MATERIAL_TRANSPORT_BLOCK_BYTES = 80;

    /** @brief One typed material slot and its contained cooked dependency. */
    struct CookedMaterialTextureBinding
    {
        MaterialTextureSlotDefinition definition;
        std::string artifactPath;
        Hash::SHA256Digest expectedContentHash{};
        TextureUsage usage = TextureUsage::Color;
        bool isSRGB = true;
        TextureFallbackSemantic fallbackSemantic =
            TextureFallbackSemantic::White;
    };

    /** @brief Canonical standalone material product consumed by Runtime. */
    struct CookedMaterialArtifact
    {
        std::string logicalMaterialId;
        MaterialDefinition material;
        uint64 permutation = 0;
        std::vector<CookedMaterialTextureBinding> textureBindings;
        Hash::SHA256Digest dependencyHash{};
        Hash::SHA256Digest contentHash{};
    };

    /**
     * @brief Canonical shader permutation identity for one finalized material.
     *
     * The packed value is intentionally derived only from immutable pipeline
     * routing fields. Dynamic numeric factors remain in the parameter block.
     */
    [[nodiscard]] uint64 GetCookedMaterialPermutation(
        const MaterialStaticDescriptor& descriptor) noexcept;

    /**
     * @brief Canonicalize binding order and seal layout/dependency hashes.
     *
     * Call this once after authoring an artifact and before serialization.
     */
    [[nodiscard]] bool FinalizeCookedMaterialArtifact(
        CookedMaterialArtifact& artifact,
        std::string& outError);

    /** @brief Strictly validate an already finalized artifact. */
    [[nodiscard]] bool ValidateCookedMaterialArtifact(
        const CookedMaterialArtifact& artifact,
        std::string& outError);

    /** @brief Serialize one deterministic material artifact envelope. */
    [[nodiscard]] bool SerializeCookedMaterialArtifact(
        const CookedMaterialArtifact& artifact,
        std::vector<uint8>& outBytes,
        std::string& outError);

    /** @brief Parse and fully validate one material artifact envelope. */
    [[nodiscard]] bool DeserializeCookedMaterialArtifact(
        std::span<const uint8> bytes,
        CookedMaterialArtifact& outArtifact,
        std::string& outError);
} // namespace RVX::Resource
