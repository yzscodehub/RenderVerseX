#include "Resource/Cooked/CookedMaterialArtifact.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <limits>
#include <string>
#include <vector>

namespace
{
    RVX::Resource::CookedMaterialTextureBinding MakeBinding(
        RVX::MaterialTextureSlot slot,
        std::string path)
    {
        RVX::Resource::CookedMaterialTextureBinding binding;
        binding.definition.slot = slot;
        binding.artifactPath = std::move(path);
        binding.expectedContentHash = RVX::Hash::ComputeSHA256(
            binding.artifactPath.data(), binding.artifactPath.size());
        switch (slot)
        {
            case RVX::MaterialTextureSlot::BaseColor:
            case RVX::MaterialTextureSlot::ToonRamp:
            case RVX::MaterialTextureSlot::SpecularColor:
                binding.usage = RVX::Resource::TextureUsage::Color;
                binding.isSRGB = true;
                break;
            case RVX::MaterialTextureSlot::Emissive:
                binding.usage = RVX::Resource::TextureUsage::Color;
                binding.isSRGB = true;
                binding.fallbackSemantic =
                    RVX::Resource::TextureFallbackSemantic::Black;
                break;
            case RVX::MaterialTextureSlot::Normal:
            case RVX::MaterialTextureSlot::ClearcoatNormal:
                binding.usage = RVX::Resource::TextureUsage::Normal;
                binding.isSRGB = false;
                binding.fallbackSemantic =
                    RVX::Resource::TextureFallbackSemantic::FlatNormal;
                break;
            default:
                binding.usage = RVX::Resource::TextureUsage::Data;
                binding.isSRGB = false;
                break;
        }
        return binding;
    }

    RVX::Resource::CookedMaterialArtifact MakeArtifact()
    {
        RVX::Resource::CookedMaterialArtifact artifact;
        artifact.logicalMaterialId = "Materials/PolishedMetal";
        artifact.material.descriptor.featureMask = 0x3u;
        artifact.material.parameters.textureFlags = 0x3u;
        artifact.material.parameters.baseColorFactor =
            {0.5f, 0.6f, 0.7f, 1.0f};
        artifact.material.parameters.metallicFactor = 0.9f;
        artifact.material.parameters.roughnessFactor = 0.2f;
        artifact.permutation = 17;
        artifact.textureBindings.push_back(MakeBinding(
            RVX::MaterialTextureSlot::Normal, "textures/normal.rva"));
        artifact.textureBindings.push_back(MakeBinding(
            RVX::MaterialTextureSlot::BaseColor, "textures/albedo.rva"));
        std::string error;
        EXPECT_TRUE(RVX::Resource::FinalizeCookedMaterialArtifact(
            artifact, error)) << error;
        return artifact;
    }
} // namespace

TEST(CookedMaterialArtifactValidation, RoundTripIsDeterministicAndCanonical)
{
    RVX::Resource::CookedMaterialArtifact artifact = MakeArtifact();
    ASSERT_EQ(artifact.textureBindings.size(), 2u);
    EXPECT_EQ(artifact.textureBindings[0].definition.slot,
              RVX::MaterialTextureSlot::BaseColor);

    std::vector<RVX::uint8> first;
    std::vector<RVX::uint8> second;
    std::string error;
    ASSERT_TRUE(RVX::Resource::SerializeCookedMaterialArtifact(
        artifact, first, error)) << error;
    ASSERT_TRUE(RVX::Resource::SerializeCookedMaterialArtifact(
        artifact, second, error)) << error;
    EXPECT_EQ(first, second);

    RVX::Resource::CookedMaterialArtifact decoded;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedMaterialArtifact(
        first, decoded, error)) << error;
    EXPECT_EQ(decoded.logicalMaterialId, artifact.logicalMaterialId);
    EXPECT_EQ(decoded.permutation, artifact.permutation);
    EXPECT_EQ(decoded.permutation, RVX::Resource::GetCookedMaterialPermutation(
        decoded.material.descriptor));
    EXPECT_EQ(decoded.dependencyHash, artifact.dependencyHash);
    EXPECT_NE(decoded.contentHash, RVX::Hash::SHA256Digest{});
    ASSERT_EQ(decoded.textureBindings.size(), 2u);
    EXPECT_EQ(decoded.textureBindings[1].artifactPath, "textures/normal.rva");
    EXPECT_EQ(decoded.textureBindings[1].expectedContentHash,
              artifact.textureBindings[1].expectedContentHash);
    EXPECT_EQ(decoded.material.descriptor.parameterLayoutHash,
              RVX::GetMaterialParameterLayoutHashV2());
}

TEST(CookedMaterialArtifactValidation,
     V2SpecularAndClearcoatParametersAndSlotsRoundTripDeterministically)
{
    auto artifact = MakeArtifact();
    artifact.material.parameters.specularFactor = 0.75f;
    artifact.material.parameters.specularColor = {1.25f, 0.8f, 0.6f};
    artifact.material.parameters.clearcoatFactor = 0.9f;
    artifact.material.parameters.clearcoatRoughness = 0.15f;
    artifact.material.parameters.clearcoatNormalScale = 0.6f;
    artifact.textureBindings.push_back(MakeBinding(
        RVX::MaterialTextureSlot::Specular, "textures/specular.rva"));
    artifact.textureBindings.push_back(MakeBinding(
        RVX::MaterialTextureSlot::SpecularColor,
        "textures/specular_color.rva"));
    artifact.textureBindings.push_back(MakeBinding(
        RVX::MaterialTextureSlot::Clearcoat, "textures/clearcoat.rva"));
    artifact.textureBindings.push_back(MakeBinding(
        RVX::MaterialTextureSlot::ClearcoatRoughness,
        "textures/clearcoat_roughness.rva"));
    artifact.textureBindings.push_back(MakeBinding(
        RVX::MaterialTextureSlot::ClearcoatNormal,
        "textures/clearcoat_normal.rva"));

    std::string error;
    ASSERT_TRUE(RVX::Resource::FinalizeCookedMaterialArtifact(artifact, error))
        << error;
    EXPECT_NE(artifact.material.descriptor.featureMask &
                  RVX::RVX_MATERIAL_FEATURE_SPECULAR,
              0u);
    EXPECT_NE(artifact.material.descriptor.featureMask &
                  RVX::RVX_MATERIAL_FEATURE_CLEARCOAT,
              0u);
    EXPECT_EQ(artifact.material.descriptor.parameterLayoutHash,
              RVX::GetMaterialParameterLayoutHashV2());

    std::vector<RVX::uint8> first;
    std::vector<RVX::uint8> second;
    ASSERT_TRUE(RVX::Resource::SerializeCookedMaterialArtifact(
        artifact, first, error)) << error;
    ASSERT_TRUE(RVX::Resource::SerializeCookedMaterialArtifact(
        artifact, second, error)) << error;
    EXPECT_EQ(first, second);

    RVX::Resource::CookedMaterialArtifact decoded;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedMaterialArtifact(
        first, decoded, error)) << error;
    EXPECT_FLOAT_EQ(decoded.material.parameters.specularFactor, 0.75f);
    EXPECT_EQ(decoded.material.parameters.specularColor,
              (RVX::Vec3{1.25f, 0.8f, 0.6f}));
    EXPECT_FLOAT_EQ(decoded.material.parameters.clearcoatFactor, 0.9f);
    EXPECT_FLOAT_EQ(decoded.material.parameters.clearcoatRoughness, 0.15f);
    EXPECT_FLOAT_EQ(decoded.material.parameters.clearcoatNormalScale, 0.6f);
    EXPECT_EQ(decoded.textureBindings.size(), 7u);
}

TEST(CookedMaterialArtifactValidation,
     ToonParametersRoundTripWithoutStandardLitFallback)
{
    auto artifact = MakeArtifact();
    artifact.logicalMaterialId = "Materials/ToonRoundTrip";
    artifact.material.descriptor.shadingModel = RVX::MaterialShadingModel::ToonLit;
    artifact.material.descriptor.programFamily = std::string(
        RVX::GetMaterialProgramFamily(RVX::MaterialShadingModel::ToonLit));
    artifact.material.parameters.toonBands = 7.0f;
    artifact.material.parameters.toonSpecularThreshold = 0.58f;
    artifact.material.parameters.toonRimStrength = 1.75f;
    artifact.material.parameters.toonOutlineWidth = 2.25f;
    artifact.material.parameters.toonShadowTint = {0.1f, 0.3f, 0.9f};

    std::string error;
    ASSERT_TRUE(RVX::Resource::FinalizeCookedMaterialArtifact(artifact, error))
        << error;
    std::vector<RVX::uint8> bytes;
    ASSERT_TRUE(RVX::Resource::SerializeCookedMaterialArtifact(
        artifact, bytes, error)) << error;

    RVX::Resource::CookedMaterialArtifact decoded;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedMaterialArtifact(
        bytes, decoded, error)) << error;
    EXPECT_EQ(decoded.material.descriptor.shadingModel,
              RVX::MaterialShadingModel::ToonLit);
    EXPECT_EQ(decoded.material.descriptor.programFamily, "toon-lit-v2");
    EXPECT_FLOAT_EQ(decoded.material.parameters.toonBands, 7.0f);
    EXPECT_FLOAT_EQ(decoded.material.parameters.toonSpecularThreshold, 0.58f);
    EXPECT_FLOAT_EQ(decoded.material.parameters.toonRimStrength, 1.75f);
    EXPECT_FLOAT_EQ(decoded.material.parameters.toonOutlineWidth, 2.25f);
    EXPECT_EQ(decoded.material.parameters.toonShadowTint,
              (RVX::Vec3{0.1f, 0.3f, 0.9f}));
}

TEST(CookedMaterialArtifactValidation, InvalidContractFailsClosed)
{
    std::string error;
    std::vector<RVX::uint8> bytes;

    {
        auto artifact = MakeArtifact();
        artifact.material.descriptor.parameterLayoutHash ^= 1u;
        EXPECT_FALSE(RVX::Resource::SerializeCookedMaterialArtifact(
            artifact, bytes, error));
        EXPECT_NE(error.find("layout"), std::string::npos);
    }
    {
        auto artifact = MakeArtifact();
        artifact.dependencyHash[0] ^= 1u;
        EXPECT_FALSE(RVX::Resource::SerializeCookedMaterialArtifact(
            artifact, bytes, error));
        EXPECT_NE(error.find("dependency hash"), std::string::npos);
    }
    {
        auto artifact = MakeArtifact();
        artifact.permutation ^= 1u;
        EXPECT_FALSE(RVX::Resource::SerializeCookedMaterialArtifact(
            artifact, bytes, error));
        EXPECT_NE(error.find("permutation"), std::string::npos);
    }
    {
        auto artifact = MakeArtifact();
        artifact.material.descriptor.programFamily = "arbitrary-shader";
        EXPECT_FALSE(RVX::Resource::SerializeCookedMaterialArtifact(
            artifact, bytes, error));
    }
    {
        auto artifact = MakeArtifact();
        artifact.material.parameters.roughnessFactor =
            std::numeric_limits<float>::quiet_NaN();
        EXPECT_FALSE(RVX::Resource::SerializeCookedMaterialArtifact(
            artifact, bytes, error));
    }
    {
        auto artifact = MakeArtifact();
        artifact.material.parameters.clearcoatFactor = 0.5f;
        EXPECT_FALSE(RVX::Resource::SerializeCookedMaterialArtifact(
            artifact, bytes, error));
        EXPECT_NE(error.find("feature identity"), std::string::npos);
    }
    {
        auto artifact = MakeArtifact();
        artifact.textureBindings.push_back(MakeBinding(
            RVX::MaterialTextureSlot::Clearcoat, "textures/clearcoat.rva"));
        EXPECT_FALSE(RVX::Resource::FinalizeCookedMaterialArtifact(
            artifact, error));
        EXPECT_NE(error.find("inactive"), std::string::npos);
    }
    {
        auto artifact = MakeArtifact();
        auto binding = MakeBinding(
            RVX::MaterialTextureSlot::Specular, "textures/specular.rva");
        binding.usage = RVX::Resource::TextureUsage::Color;
        binding.isSRGB = true;
        artifact.textureBindings.push_back(std::move(binding));
        EXPECT_FALSE(RVX::Resource::FinalizeCookedMaterialArtifact(
            artifact, error));
        EXPECT_NE(error.find("texture dependency"), std::string::npos);
    }
}

TEST(CookedMaterialArtifactValidation, TextureDependenciesAreStrict)
{
    std::string error;
    {
        auto artifact = MakeArtifact();
        artifact.textureBindings[0].artifactPath = "../escape.rva";
        EXPECT_FALSE(RVX::Resource::FinalizeCookedMaterialArtifact(
            artifact, error));
    }
    {
        auto artifact = MakeArtifact();
        artifact.textureBindings[0].expectedContentHash = {};
        EXPECT_FALSE(RVX::Resource::FinalizeCookedMaterialArtifact(
            artifact, error));
        EXPECT_NE(error.find("dependency"), std::string::npos);
    }
    {
        auto first = MakeArtifact();
        auto replacement = first;
        replacement.textureBindings[0].expectedContentHash[0] ^= 1u;
        ASSERT_TRUE(RVX::Resource::FinalizeCookedMaterialArtifact(
            replacement, error)) << error;
        EXPECT_NE(first.dependencyHash, replacement.dependencyHash);
    }
    {
        auto artifact = MakeArtifact();
        artifact.textureBindings.push_back(artifact.textureBindings.front());
        EXPECT_FALSE(RVX::Resource::FinalizeCookedMaterialArtifact(
            artifact, error));
        EXPECT_NE(error.find("duplicate"), std::string::npos);
    }
    {
        auto artifact = MakeArtifact();
        artifact.textureBindings[0].definition.uvSet = 2;
        EXPECT_FALSE(RVX::Resource::FinalizeCookedMaterialArtifact(
            artifact, error));
    }
    {
        auto artifact = MakeArtifact();
        artifact.textureBindings[0].definition.scale.x = 0.0f;
        EXPECT_TRUE(RVX::Resource::FinalizeCookedMaterialArtifact(
            artifact, error)) << error;
    }
    {
        auto artifact = MakeArtifact();
        artifact.textureBindings[0].definition.scale.x =
            std::numeric_limits<float>::quiet_NaN();
        EXPECT_FALSE(RVX::Resource::FinalizeCookedMaterialArtifact(
            artifact, error));
    }
}

TEST(CookedMaterialArtifactValidation, EnvelopeRejectsCorruptionAndOldMagic)
{
    auto artifact = MakeArtifact();
    std::vector<RVX::uint8> bytes;
    std::string error;
    ASSERT_TRUE(RVX::Resource::SerializeCookedMaterialArtifact(
        artifact, bytes, error)) << error;

    bytes.back() ^= 0x5au;
    RVX::Resource::CookedMaterialArtifact decoded;
    EXPECT_FALSE(RVX::Resource::DeserializeCookedMaterialArtifact(
        bytes, decoded, error));
    EXPECT_NE(error.find("hash"), std::string::npos);

    for (const std::string_view retired : {
             std::string_view("RVX_MATERIAL_ARTIFACT_V0"),
             std::string_view("RVX_MATERIAL_ARTIFACT_V1")})
    {
        std::vector<RVX::uint8> retiredBytes(retired.begin(), retired.end());
        EXPECT_FALSE(RVX::Resource::DeserializeCookedMaterialArtifact(
            retiredBytes, decoded, error));
    }
}

namespace
{
    using namespace RVX;
    using namespace RVX::Resource;

    // Pin the wire format independently of Writer, Reader and host padding.
    constexpr size_t EnvelopeBytes = 24 + 4 + 8 + 32;
    constexpr size_t BlockBytes = 4 + 4 + 8 + 80;
    constexpr size_t DependencyBytes = 32;

    void StoreWord(std::vector<uint8>& bytes, size_t offset, uint32 word)
    {
        for (size_t i = 0; i < 4; ++i)
            bytes.at(offset + i) = static_cast<uint8>(word >> (8 * i));
    }

    void Reseal(std::vector<uint8>& bytes)
    {
        // Exercise structural and semantic rejection after a valid checksum.
        ASSERT_GE(bytes.size(), EnvelopeBytes);
        StoreWord(bytes, 28, static_cast<uint32>(bytes.size() - EnvelopeBytes));
        StoreWord(bytes, 32, 0);
        const auto hash = Hash::ComputeSHA256(bytes.data() + EnvelopeBytes, bytes.size() - EnvelopeBytes);
        std::copy(hash.begin(), hash.end(), bytes.begin() + 36);
    }

    void ExpectRejected(const std::vector<uint8>& bytes)
    {
        auto output = MakeArtifact();
        std::string error;
        EXPECT_FALSE(DeserializeCookedMaterialArtifact(bytes, output, error));
        EXPECT_FALSE(error.empty());
        EXPECT_TRUE(output.logicalMaterialId.empty());
        EXPECT_TRUE(output.textureBindings.empty());
        EXPECT_EQ(output.material.parameters.transport, MaterialTransportParameters{});
        EXPECT_EQ(output.contentHash, Hash::SHA256Digest{});
    }

    CookedMaterialArtifact TransportMaterial(uint32 flags)
    {
        auto artifact = MakeArtifact();
        auto& descriptor = artifact.material.descriptor;
        auto& parameters = artifact.material.parameters;
        auto& t = parameters.transport;
        t.flags = flags;
        if (flags & RVX_MATERIAL_TRANSPORT_ANISOTROPY)
        {
            t.anisotropyStrength = 0.73f;
            t.anisotropyRotation = -1.125f;
        }
        if (flags & RVX_MATERIAL_TRANSPORT_SHEEN)
        {
            t.sheenColor = {0.6f, 0.16f, 0.04f};
            t.sheenRoughness = 0.35f;
        }
        if (flags == RVX_MATERIAL_TRANSPORT_LEAF)
        {
            descriptor.cullMode = MaterialCullMode::NoCull;
            parameters.doubleSided = true;
            t.leafColor = {0.05f, 0.85f, 0.1f};
            t.leafWeight = 0.4f;
        }
        if (flags == RVX_MATERIAL_TRANSPORT_SOLID)
        {
            descriptor.shadingModel = MaterialShadingModel::ThinTransmission;
            descriptor.programFamily = GetMaterialProgramFamily(descriptor.shadingModel);
            descriptor.blendMode = MaterialBlendMode::AlphaBlend;
            descriptor.translucencyPhase = MaterialTranslucencyPhase::Standard;
            descriptor.shadowPolicy = MaterialShadowPolicy::None;
            parameters.alphaMode = MaterialSourceAlphaMode::Blend;
            parameters.transmission = 0.9f;
            parameters.thickness = 0.04f;
            parameters.attenuationDistance = 0.8f;
            parameters.attenuationColor = {0.2f, 0.6f, 0.5f};
        }
        if (flags == RVX_MATERIAL_TRANSPORT_SUBSURFACE)
        {
            t.meanFreePathMeters = {0.003f, 0.0012f, 0.0008f};
            t.subsurfaceWeight = 0.68f;
        }
        if (flags == RVX_MATERIAL_TRANSPORT_FIBER)
        {
            t.fiberAbsorption = {1.0f, 5.0f, 18.0f};
            t.longitudinalRoughness = 0.17f;
            t.azimuthalRoughness = 0.76f;
        }
        std::string error;
        EXPECT_TRUE(FinalizeCookedMaterialArtifact(artifact, error)) << error;
        return artifact;
    }

    TEST(CookedMaterialArtifactValidation, DefaultProductKeepsTheOriginalV2WireDigest)
    {
        CookedMaterialArtifact legacy;
        legacy.logicalMaterialId = "legacy";
        std::string error;
        ASSERT_TRUE(FinalizeCookedMaterialArtifact(legacy, error)) << error;
        std::vector<uint8> bytes;
        ASSERT_TRUE(SerializeCookedMaterialArtifact(legacy, bytes, error)) << error;
        // Independently packed V2 default StandardLit, no textures, id "legacy".
        EXPECT_EQ(bytes.size(), 349u);
        EXPECT_EQ(Hash::FormatSHA256Digest(Hash::ComputeSHA256(bytes.data(), bytes.size())),
                  "a1924ff42cd7f36378f82cf3e505c5d58913214d6d057f1ca2c496c19bbc344c");
        auto decoded = TransportMaterial(RVX_MATERIAL_TRANSPORT_FIBER);
        ASSERT_TRUE(DeserializeCookedMaterialArtifact(bytes, decoded, error)) << error;
        EXPECT_EQ(decoded.material.parameters.transport, MaterialTransportParameters{});
        EXPECT_EQ(decoded.material.descriptor.parameterLayoutHash, 0xc2bcc477c4ed67b3ull);
        std::vector<uint8> again;
        ASSERT_TRUE(SerializeCookedMaterialArtifact(decoded, again, error)) << error;
        EXPECT_EQ(bytes, again);
    }

    TEST(CookedMaterialArtifactValidation, V3AllAuthoredTransportModelsRoundTripWithDistinctIdentity)
    {
        const auto base = MakeArtifact();
        std::vector<uint8> previous;
        std::string error;
        ASSERT_TRUE(SerializeCookedMaterialArtifact(base, previous, error)) << error;
        for (uint32 flags : {RVX_MATERIAL_TRANSPORT_ANISOTROPY, RVX_MATERIAL_TRANSPORT_SHEEN,
                             RVX_MATERIAL_TRANSPORT_ANISOTROPY | RVX_MATERIAL_TRANSPORT_SHEEN,
                             RVX_MATERIAL_TRANSPORT_LEAF, RVX_MATERIAL_TRANSPORT_SOLID,
                             RVX_MATERIAL_TRANSPORT_SUBSURFACE, RVX_MATERIAL_TRANSPORT_FIBER})
        {
            SCOPED_TRACE(flags);
            const auto source = TransportMaterial(flags);
            std::vector<uint8> bytes;
            ASSERT_TRUE(SerializeCookedMaterialArtifact(source, bytes, error)) << error;
            ASSERT_GT(bytes.size(), EnvelopeBytes + BlockBytes + DependencyBytes);
            EXPECT_TRUE(std::equal(RVX_MATERIAL_ARTIFACT_MAGIC_V3.begin(),
                                   RVX_MATERIAL_ARTIFACT_MAGIC_V3.end(), bytes.begin()));
            EXPECT_EQ(bytes[24], 3u);
            if (flags != RVX_MATERIAL_TRANSPORT_SOLID)
                EXPECT_EQ(bytes.size(), previous.size() + BlockBytes);
            CookedMaterialArtifact decoded;
            ASSERT_TRUE(DeserializeCookedMaterialArtifact(bytes, decoded, error)) << error;
            EXPECT_EQ(decoded.material.parameters.transport, source.material.parameters.transport);
            EXPECT_EQ(decoded.material.parameters.thickness, source.material.parameters.thickness);
            EXPECT_EQ(decoded.material.parameters.attenuationColor, source.material.parameters.attenuationColor);
            EXPECT_EQ(decoded.material.descriptor.parameterLayoutHash, GetMaterialParameterLayoutHashV3());
            EXPECT_EQ(decoded.dependencyHash, base.dependencyHash);
            EXPECT_EQ(decoded.permutation & RVX_MATERIAL_TRANSPORT_FEATURE_MASK,
                      static_cast<uint64>(flags) << RVX_MATERIAL_TRANSPORT_FEATURE_SHIFT);
            EXPECT_EQ(decoded.permutation, source.permutation);
            std::vector<uint8> again;
            ASSERT_TRUE(SerializeCookedMaterialArtifact(decoded, again, error)) << error;
            EXPECT_EQ(again, bytes);
        }
    }

    TEST(CookedMaterialArtifactValidation, ExplicitZeroStrengthStillUsesV3AndScalarChangesKeepPermutation)
    {
        auto source = TransportMaterial(RVX_MATERIAL_TRANSPORT_ANISOTROPY);
        std::string error;
        std::vector<uint8> first, second;
        ASSERT_TRUE(SerializeCookedMaterialArtifact(source, first, error)) << error;
        source.material.parameters.transport.anisotropyStrength = 0;
        source.material.parameters.transport.anisotropyRotation = 0;
        ASSERT_TRUE(SerializeCookedMaterialArtifact(source, second, error)) << error;
        CookedMaterialArtifact a, b;
        ASSERT_TRUE(DeserializeCookedMaterialArtifact(first, a, error)) << error;
        ASSERT_TRUE(DeserializeCookedMaterialArtifact(second, b, error)) << error;
        EXPECT_NE(a.contentHash, b.contentHash);
        EXPECT_EQ(a.permutation, b.permutation);
        EXPECT_EQ(b.material.parameters.transport.flags, RVX_MATERIAL_TRANSPORT_ANISOTROPY);
        source.material.parameters.transport = {};
        ASSERT_TRUE(FinalizeCookedMaterialArtifact(source, error)) << error;
        ASSERT_TRUE(SerializeCookedMaterialArtifact(source, first, error)) << error;
        ASSERT_TRUE(SerializeCookedMaterialArtifact(MakeArtifact(), second, error)) << error;
        EXPECT_EQ(first, second);
    }

    TEST(CookedMaterialArtifactValidation, RefusesToWriteInvalidOrUndeclaredTransport)
    {
        std::string error;
        std::vector<uint8> bytes{42};
        auto disabled = MakeArtifact();
        disabled.material.parameters.transport.sheenRoughness = 0.4f;
        EXPECT_FALSE(SerializeCookedMaterialArtifact(disabled, bytes, error));
        EXPECT_TRUE(bytes.empty());
        EXPECT_FALSE(FinalizeCookedMaterialArtifact(disabled, error));
        auto leaf = TransportMaterial(RVX_MATERIAL_TRANSPORT_LEAF);
        leaf.material.parameters.doubleSided = false;
        leaf.material.descriptor.cullMode = MaterialCullMode::Back;
        EXPECT_FALSE(FinalizeCookedMaterialArtifact(leaf, error));
        auto solid = TransportMaterial(RVX_MATERIAL_TRANSPORT_SOLID);
        solid.material.parameters.thickness = 0;
        EXPECT_FALSE(FinalizeCookedMaterialArtifact(solid, error));
        auto fiber = TransportMaterial(RVX_MATERIAL_TRANSPORT_FIBER);
        fiber.material.parameters.transport.fiberAbsorption.x = -0.1f;
        EXPECT_FALSE(FinalizeCookedMaterialArtifact(fiber, error));
        auto subsurface = TransportMaterial(RVX_MATERIAL_TRANSPORT_SUBSURFACE);
        subsurface.material.parameters.transport.meanFreePathMeters.y = 0;
        EXPECT_FALSE(FinalizeCookedMaterialArtifact(subsurface, error));
        for (uint32 flags : {0x80000000u, RVX_MATERIAL_TRANSPORT_SHEEN | RVX_MATERIAL_TRANSPORT_FIBER})
        {
            auto bad = MakeArtifact();
            bad.material.parameters.transport.flags = flags;
            EXPECT_FALSE(FinalizeCookedMaterialArtifact(bad, error));
        }
    }

    TEST(CookedMaterialArtifactValidation, V3ResealedCorruptionCannotBypassBlockAndSemanticChecks)
    {
        const auto source = TransportMaterial(RVX_MATERIAL_TRANSPORT_ANISOTROPY);
        std::vector<uint8> bytes;
        std::string error;
        ASSERT_TRUE(SerializeCookedMaterialArtifact(source, bytes, error)) << error;
        ASSERT_GT(bytes.size(), EnvelopeBytes + BlockBytes + DependencyBytes);
        const size_t header = bytes.size() - DependencyBytes - BlockBytes;
        const size_t data = header + 16;
        // Independent little-endian offsets also pin the values' wire order.
        auto checkWord = [&](size_t offset, uint32 expected)
        {
            auto copy = bytes;
            StoreWord(copy, offset, expected);
            EXPECT_EQ(copy, bytes);
        };
        checkWord(header, 1u);
        checkWord(header + 4, 80u);
        checkWord(data, RVX_MATERIAL_TRANSPORT_ANISOTROPY);
        checkWord(data + 4, std::bit_cast<uint32>(0.73f));
        checkWord(data + 8, std::bit_cast<uint32>(-1.125f));
        auto rejectWord = [&](size_t offset, uint32 replacement)
        {
            SCOPED_TRACE(offset);
            SCOPED_TRACE(replacement);
            auto copy = bytes;
            StoreWord(copy, offset, replacement);
            Reseal(copy);
            ExpectRejected(copy);
        };
        rejectWord(header, 2u);
        rejectWord(header + 4, 79u);
        rejectWord(header + 4, 81u);
        rejectWord(header + 4, 0xffffffffu);
        rejectWord(header + 8, static_cast<uint32>(GetMaterialParameterLayoutHashV3()) ^ 1u);
        rejectWord(data, 0u);
        rejectWord(data, 0x80000001u);
        rejectWord(data, RVX_MATERIAL_TRANSPORT_ANISOTROPY | RVX_MATERIAL_TRANSPORT_FIBER);
        rejectWord(data, RVX_MATERIAL_TRANSPORT_ANISOTROPY | RVX_MATERIAL_TRANSPORT_SHEEN);
        rejectWord(data + 4, std::bit_cast<uint32>(1.1f));
        rejectWord(data + 8, 0x7fc00000u);
        rejectWord(data + 8, 0x7f800000u);
        rejectWord(data + 12, std::bit_cast<uint32>(0.4f)); // Disabled sheen.
        rejectWord(data + 76, std::bit_cast<uint32>(0.8f)); // Disabled fiber.

        auto damaged = bytes;
        damaged[data + 4] ^= 1;
        ExpectRejected(damaged);
        damaged = bytes;
        damaged.erase(damaged.begin() + data + 79);
        Reseal(damaged);
        ExpectRejected(damaged);
        damaged = bytes;
        damaged.push_back(0);
        Reseal(damaged);
        ExpectRejected(damaged);
    }

    TEST(CookedMaterialArtifactValidation, EnvelopeWriterAndPayloadVersionsCannotBeMixed)
    {
        std::vector<uint8> base, extended;
        std::string error;
        ASSERT_TRUE(SerializeCookedMaterialArtifact(MakeArtifact(), base, error)) << error;
        ASSERT_TRUE(SerializeCookedMaterialArtifact(
            TransportMaterial(RVX_MATERIAL_TRANSPORT_SHEEN), extended, error)) << error;
        ASSERT_EQ(extended.size(), base.size() + BlockBytes);
        constexpr size_t abiEnd = EnvelopeBytes + 4 + RVX_MATERIAL_ARTIFACT_WRITER_ABI.size();
        const size_t descriptor = abiEnd + 4 + MakeArtifact().logicalMaterialId.size();
        const size_t layout = descriptor + 18 + 4 + std::string_view("standard-lit-v2").size();
        ASSERT_GT(base.size(), layout + 16);
        for (size_t offset : {size_t{23}, size_t{24}, abiEnd - 1, descriptor + 1,
                              descriptor + 10, layout, layout + 8})
        {
            SCOPED_TRACE(offset);
            auto copy = extended;
            copy[offset] ^= 1;
            Reseal(copy);
            ExpectRejected(copy);
        }
        // Disguise every outer identity together, including the writer tag.
        // A valid checksum still cannot authorize extra or missing fields.
        auto disguised = extended;
        std::copy_n(base.begin(), abiEnd, disguised.begin());
        Reseal(disguised);
        ExpectRejected(disguised);
        disguised = base;
        std::copy_n(extended.begin(), abiEnd, disguised.begin());
        Reseal(disguised);
        ExpectRejected(disguised);
        // V3 must carry an explicit nonzero selection even when every other
        // field, including the complete V2 routing identity, matches V2.
        auto zero = MakeArtifact();
        zero.material.parameters.transport.flags = RVX_MATERIAL_TRANSPORT_SHEEN;
        ASSERT_TRUE(FinalizeCookedMaterialArtifact(zero, error)) << error;
        ASSERT_TRUE(SerializeCookedMaterialArtifact(zero, disguised, error)) << error;
        std::copy(base.begin() + descriptor, base.begin() + layout + 16,
                  disguised.begin() + descriptor);
        StoreWord(disguised, disguised.size() - DependencyBytes - BlockBytes + 16, 0);
        Reseal(disguised);
        ExpectRejected(disguised);
    }
}
