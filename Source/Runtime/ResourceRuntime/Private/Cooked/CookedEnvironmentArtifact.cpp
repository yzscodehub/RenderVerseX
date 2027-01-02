/** @file CookedEnvironmentArtifact.cpp @brief Deterministic float16 IBL IO */

#include "Resource/Cooked/CookedEnvironmentArtifact.h"

#include "CookedArtifactIO.h"
#include "Resource/Types/TextureResource.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <string_view>

namespace RVX::Resource
{
namespace
{
    constexpr uint32 EnvironmentTextureCount = 4;
    constexpr uint32 MaxTextureDimension = 16384;
    constexpr uint32 MaxMipLevels = 32;
    constexpr uint32 CubemapLayerCount = 6;
    constexpr uint32 LocalProbeTexels = 8;
    constexpr uint32 MaxProbeAxis = 64;

    bool IsVolumeExtent(uint32 width, uint32 height)
    {
        return width >= 2 * LocalProbeTexels && width <= MaxProbeAxis * LocalProbeTexels &&
               width % LocalProbeTexels == 0 && height >= 5 &&
               height <= 1 + MaxProbeAxis * MaxProbeAxis;
    }

    uint16 FloatToHalfBits(float32 value)
    {
        const uint32 bits = std::bit_cast<uint32>(value);
        const uint32 sign = (bits >> 16u) & 0x8000u;
        const uint32 exponent = (bits >> 23u) & 0xffu;
        const uint32 mantissa = bits & 0x7fffffu;
        if (exponent == 0xffu)
            return static_cast<uint16>(sign | 0x7c00u |
                (mantissa == 0 ? 0u : 0x0200u));

        const int32 adjustedExponent = static_cast<int32>(exponent) - 127 + 15;
        if (adjustedExponent >= 31)
            return static_cast<uint16>(sign | 0x7c00u);
        if (adjustedExponent <= 0)
        {
            if (adjustedExponent < -10)
                return static_cast<uint16>(sign);
            uint32 normalized = mantissa | 0x800000u;
            const uint32 shift = static_cast<uint32>(14 - adjustedExponent);
            uint32 halfMantissa = normalized >> shift;
            const uint32 roundBit = (normalized >> (shift - 1u)) & 1u;
            const uint32 stickyMask = (uint32{1} << (shift - 1u)) - 1u;
            if (roundBit && ((normalized & stickyMask) != 0 ||
                             (halfMantissa & 1u) != 0))
                ++halfMantissa;
            return static_cast<uint16>(sign | halfMantissa);
        }

        uint32 halfExponent = static_cast<uint32>(adjustedExponent) << 10u;
        uint32 halfMantissa = mantissa >> 13u;
        const uint32 remainder = mantissa & 0x1fffu;
        if (remainder > 0x1000u ||
            (remainder == 0x1000u && (halfMantissa & 1u) != 0))
        {
            ++halfMantissa;
            if (halfMantissa == 0x400u)
            {
                halfMantissa = 0;
                halfExponent += 0x400u;
                if (halfExponent >= 0x7c00u)
                    halfExponent = 0x7c00u;
            }
        }
        return static_cast<uint16>(sign | halfExponent | halfMantissa);
    }

    bool ComputeElementCount(
        uint32 width,
        uint32 height,
        uint32 mipLevels,
        uint32 arrayLayers,
        uint64& outCount)
    {
        outCount = 0;
        for (uint32 mip = 0; mip < mipLevels; ++mip)
        {
            const uint64 mipWidth = std::max<uint32>(1, width >> mip);
            const uint64 mipHeight = std::max<uint32>(1, height >> mip);
            const uint64 texels = mipWidth * mipHeight * arrayLayers;
            if (texels > (std::numeric_limits<uint64>::max() - outCount) / 4u)
                return false;
            outCount += texels * 4u;
        }
        return true;
    }

    Hash::SHA256Digest HashHalfPayload(std::span<const uint16> values)
    {
        if constexpr (std::endian::native == std::endian::little)
            return Hash::ComputeSHA256(values.data(), values.size_bytes());
        CookedArtifactIO::Writer bytes;
        for (uint16 value : values)
            bytes.U16(value);
        return Hash::ComputeSHA256(bytes.Data().data(), bytes.Data().size());
    }

    bool IsZeroDigest(const Hash::SHA256Digest& digest)
    {
        return std::all_of(digest.begin(), digest.end(),
                           [](uint8 value) { return value == 0; });
    }

    uint32 ProbeAxisSize(uint16 bits)
    {
        for (uint32 count = 2; count <= MaxProbeAxis; ++count)
        {
            if (FloatToHalfBits(static_cast<float32>(count)) == bits)
                return count;
        }
        return 0;
    }

    bool ValidateLocalIrradiance(const CookedEnvironmentTexture& texture,
                                 std::string& outError)
    {
        const auto& values = texture.rgba16f;
        if (!IsVolumeExtent(texture.width, texture.height) || texture.mipLevels != 1 ||
            values.size() != static_cast<size_t>(texture.width) * texture.height * 4)
        {
            outError = "Local irradiance requires a single bounded 2D probe atlas";
            return false;
        }

        // Positive finite binary16 bit patterns are ordered like their values.
        constexpr uint16 HalfOne = 0x3c00;
        constexpr uint16 HalfInfinity = 0x7c00;
        constexpr uint16 HalfMaxDistance = 0x5000; // 32 m
        constexpr uint16 HalfMaxMoment = 0x6400; // 1024 m^2
        const uint32 nx = ProbeAxisSize(values[0]);
        const uint32 ny = ProbeAxisSize(values[1]);
        const uint32 nz = ProbeAxisSize(values[2]);
        const size_t rowSize = texture.width * 4u;
        if (nx * LocalProbeTexels != texture.width || 1 + ny * nz != texture.height ||
            values[3] != HalfOne || values[7] != 0 ||
            !std::all_of(values.begin() + 11, values.begin() + rowSize,
                         [](uint16 value) { return value == 0; }))
        {
            outError = "Local irradiance grid dimensions or header padding are invalid";
            return false;
        }
        for (size_t axis = 0; axis < 3; ++axis)
        {
            if ((values[4 + axis] & 0x7fffu) >= HalfInfinity ||
                values[8 + axis] == 0 || values[8 + axis] >= HalfInfinity)
            {
                outError = "Local irradiance grid origin or spacing is invalid";
                return false;
            }
        }

        bool anyValid = false;
        for (size_t base = rowSize; base < values.size(); base += LocalProbeTexels * 4)
        {
            for (size_t face = 0; face < 6; ++face)
            {
                const size_t offset = base + face * 4;
                if (values[offset] >= HalfInfinity || values[offset + 1] >= HalfInfinity ||
                    values[offset + 2] >= HalfInfinity || values[offset + 3] > HalfMaxDistance ||
                    values[base + 24 + face] > HalfMaxMoment)
                {
                    outError = "Local irradiance probe radiance or distance moments are invalid";
                    return false;
                }
            }
            const uint16 valid = values[base + 30];
            if ((valid != 0 && valid != HalfOne) || values[base + 31] != 0)
            {
                outError = "Local irradiance probe validity or padding is invalid";
                return false;
            }
            anyValid = anyValid || valid == HalfOne;
        }
        if (!anyValid)
        {
            outError = "Local irradiance volume has no valid probes";
            return false;
        }
        if (IsZeroDigest(texture.contentHash) || HashHalfPayload(values) != texture.contentHash)
        {
            outError = "Local irradiance texture content hash mismatch";
            return false;
        }
        return true;
    }
} // namespace

bool CookedEnvironmentTexture::IsValid(std::string& outError) const
{
    const bool expectedCubemap = role < CookedEnvironmentTextureRole::BrdfLut;
    if (role > CookedEnvironmentTextureRole::LocalIrradiance ||
        width == 0 || width > MaxTextureDimension || height == 0 ||
        height > MaxTextureDimension || mipLevels == 0 ||
        mipLevels > MaxMipLevels || arrayLayers == 0 ||
        cubemap != expectedCubemap ||
        (cubemap && arrayLayers != CubemapLayerCount) ||
        (!cubemap && arrayLayers != 1))
    {
        outError = "Cooked environment texture metadata is invalid";
        return false;
    }
    uint64 expectedElements = 0;
    if (!ComputeElementCount(width, height, mipLevels, arrayLayers,
                             expectedElements) ||
        expectedElements != rgba16f.size())
    {
        outError = "Cooked environment texture size does not match metadata";
        return false;
    }
    if (role == CookedEnvironmentTextureRole::LocalIrradiance &&
        !ValidateLocalIrradiance(*this, outError))
        return false;
    outError.clear();
    return true;
}

bool CookedEnvironmentArtifact::IsValid(std::string& outError) const
{
    if (sourcePath.empty() || sourcePath.find('\0') != std::string::npos ||
        importOptionsHash == 0 || !std::isfinite(intensity) || intensity <= 0.0f)
    {
        outError = "Cooked environment root metadata is invalid";
        return false;
    }
    for (size_t index = 0; index < textures.size(); ++index)
    {
        const CookedEnvironmentTexture& texture = textures[index];
        if (texture.role != static_cast<CookedEnvironmentTextureRole>(index))
        {
            outError =
                "Cooked environment texture roles are not in canonical order";
            return false;
        }
        if (!texture.IsValid(outError))
            return false;
    }
    if (localIrradiance)
    {
        if (localIrradiance->role != CookedEnvironmentTextureRole::LocalIrradiance)
        {
            outError = "Cooked environment fifth texture must be local irradiance";
            return false;
        }
        if (!localIrradiance->IsValid(outError))
            return false;
    }
    outError.clear();
    return true;
}

bool DeserializeLocalIrradianceVolume(
    std::span<const uint8> bytes,
    CookedEnvironmentTexture& outTexture,
    std::string& outError)
{
    outTexture = {};
    constexpr std::string_view Magic = "RVXIPV01";
    CookedArtifactIO::Reader reader(bytes);
    std::span<const uint8> magic;
    CookedEnvironmentTexture texture;
    texture.role = CookedEnvironmentTextureRole::LocalIrradiance;
    texture.mipLevels = 1;
    texture.arrayLayers = 1;
    if (!reader.Bytes(Magic.size(), magic) ||
        !std::equal(magic.begin(), magic.end(), Magic.begin()) ||
        !reader.U32(texture.width) || !reader.U32(texture.height) ||
        !IsVolumeExtent(texture.width, texture.height) ||
        reader.Remaining() != static_cast<size_t>(texture.width) * texture.height * 8u)
    {
        outError = "Invalid RVXIPV01 header or byte count";
        return false;
    }
    texture.rgba16f.resize(reader.Remaining() / sizeof(uint16));
    for (uint16& value : texture.rgba16f)
    {
        if (!reader.U16(value))
        {
            outError = "Truncated RVXIPV01 probe atlas";
            return false;
        }
    }
    texture.contentHash = HashHalfPayload(texture.rgba16f);
    if (!texture.IsValid(outError))
        return false;
    outTexture = std::move(texture);
    return true;
}

bool BuildCookedEnvironmentTexture(
    CookedEnvironmentTextureRole role,
    const TextureResource& texture,
    CookedEnvironmentTexture& outTexture,
    std::string& outError)
{
    outTexture = {};
    const TextureMetadata& metadata = texture.GetMetadata();
    if (role == CookedEnvironmentTextureRole::LocalIrradiance &&
        (metadata.format != TextureFormat::RGBA16F || metadata.isSRGB ||
         metadata.depth != 1 || metadata.isArray || metadata.isCubemap ||
         metadata.arrayLayers != 1 || metadata.mipLevels != 1 ||
         !IsVolumeExtent(metadata.width, metadata.height)))
    {
        outError = "Local irradiance requires a linear RGBA16F 2D atlas";
        return false;
    }
    CookedEnvironmentTexture converted;
    converted.role = role;
    converted.width = metadata.width;
    converted.height = metadata.height;
    converted.mipLevels = metadata.mipLevels;
    converted.arrayLayers = metadata.arrayLayers;
    converted.cubemap = metadata.isCubemap;

    uint64 elementCount = 0;
    if (!ComputeElementCount(converted.width, converted.height,
                             converted.mipLevels, converted.arrayLayers,
                             elementCount) ||
        elementCount > std::numeric_limits<size_t>::max())
    {
        outError = "Environment texture dimensions overflow the cooked payload";
        return false;
    }
    converted.rgba16f.resize(static_cast<size_t>(elementCount));
    const std::vector<uint8>& source = texture.GetData();
    if (metadata.format == TextureFormat::RGBA16F)
    {
        if (source.size() != converted.rgba16f.size() * sizeof(uint16))
        {
            outError = "RGBA16F environment texture byte size is invalid";
            return false;
        }
        for (size_t index = 0; index < converted.rgba16f.size(); ++index)
        {
            const size_t offset = index * 2u;
            converted.rgba16f[index] = static_cast<uint16>(source[offset]) |
                (static_cast<uint16>(source[offset + 1u]) << 8u);
        }
    }
    else if (metadata.format == TextureFormat::RGBA32F)
    {
        if (source.size() != converted.rgba16f.size() * sizeof(float32))
        {
            outError = "RGBA32F environment texture byte size is invalid";
            return false;
        }
        for (size_t index = 0; index < converted.rgba16f.size(); ++index)
        {
            float32 value = 0.0f;
            std::memcpy(&value, source.data() + index * sizeof(float32),
                        sizeof(float32));
            if (!std::isfinite(value)) value = 0.0f;
            converted.rgba16f[index] = FloatToHalfBits(value);
        }
    }
    else
    {
        outError = "Environment artifacts accept only RGBA32F or RGBA16F inputs";
        return false;
    }
    converted.contentHash = HashHalfPayload(converted.rgba16f);
    if (!converted.IsValid(outError))
        return false;
    outTexture = std::move(converted);
    outError.clear();
    return true;
}

bool SerializeCookedEnvironmentArtifact(
    const CookedEnvironmentArtifact& artifact,
    std::vector<uint8>& outBytes,
    std::string& outError)
{
    outBytes.clear();
    if (!artifact.IsValid(outError))
        return false;

    CookedArtifactIO::Writer payload;
    if (!payload.String(artifact.sourcePath, outError))
        return false;
    payload.U64(artifact.importOptionsHash);
    payload.Float(artifact.intensity);
    const bool hasVolume = artifact.localIrradiance.has_value();
    const uint32 textureCount = EnvironmentTextureCount + (hasVolume ? 1u : 0u);
    payload.U32(textureCount);
    for (uint32 index = 0; index < textureCount; ++index)
    {
        const auto& texture = index < EnvironmentTextureCount
            ? artifact.textures[index] : *artifact.localIrradiance;
        payload.U8(static_cast<uint8>(texture.role));
        payload.U8(texture.cubemap ? 1u : 0u);
        payload.U16(0);
        payload.U32(texture.width);
        payload.U32(texture.height);
        payload.U32(texture.mipLevels);
        payload.U32(texture.arrayLayers);
        payload.U64(static_cast<uint64>(texture.rgba16f.size()));
        const Hash::SHA256Digest digest = index == EnvironmentTextureCount
            ? texture.contentHash : HashHalfPayload(texture.rgba16f);
        payload.Bytes(digest);
        for (uint16 value : texture.rgba16f)
            payload.U16(value);
    }
    return CookedArtifactIO::WriteEnvelope(
        hasVolume ? RVX_ENVIRONMENT_ARTIFACT_V3_MAGIC : RVX_ENVIRONMENT_ARTIFACT_MAGIC,
        hasVolume ? RVX_ENVIRONMENT_ARTIFACT_V3_SCHEMA_VERSION : RVX_ENVIRONMENT_ARTIFACT_SCHEMA_VERSION,
        payload.Data(),
        outBytes,
        outError);
}

bool DeserializeCookedEnvironmentArtifact(
    std::span<const uint8> bytes,
    CookedEnvironmentArtifact& outArtifact,
    std::string& outError)
{
    outArtifact = {};
    std::span<const uint8> payloadBytes;
    Hash::SHA256Digest payloadHash{};
    constexpr std::string_view VolumeMagic = RVX_ENVIRONMENT_ARTIFACT_V3_MAGIC;
    const bool hasVolume = bytes.size() >= VolumeMagic.size() &&
        std::equal(VolumeMagic.begin(), VolumeMagic.end(), bytes.begin());
    if (!CookedArtifactIO::ReadEnvelope(
            bytes,
            hasVolume ? RVX_ENVIRONMENT_ARTIFACT_V3_MAGIC : RVX_ENVIRONMENT_ARTIFACT_MAGIC,
            hasVolume ? RVX_ENVIRONMENT_ARTIFACT_V3_SCHEMA_VERSION : RVX_ENVIRONMENT_ARTIFACT_SCHEMA_VERSION,
            payloadBytes,
            payloadHash,
            outError))
    {
        return false;
    }

    CookedArtifactIO::Reader payload(payloadBytes);
    CookedEnvironmentArtifact parsed;
    uint32 textureCount = 0;
    if (!payload.String(parsed.sourcePath) ||
        !payload.U64(parsed.importOptionsHash) ||
        !payload.Float(parsed.intensity) ||
        !payload.U32(textureCount) ||
        textureCount != EnvironmentTextureCount + (hasVolume ? 1u : 0u))
    {
        outError = "Cooked environment root payload is invalid";
        return false;
    }
    for (uint32 index = 0; index < textureCount; ++index)
    {
        const bool local = index == EnvironmentTextureCount;
        auto& texture = local ? parsed.localIrradiance.emplace() : parsed.textures[index];
        uint8 role = 0;
        uint8 cubemap = 0;
        uint16 reserved = 0;
        uint64 elementCount = 0;
        std::span<const uint8> digestBytes;
        if (!payload.U8(role) || role != index ||
            !payload.U8(cubemap) || cubemap > 1 ||
            !payload.U16(reserved) || reserved != 0 ||
            !payload.U32(texture.width) ||
            !payload.U32(texture.height) ||
            !payload.U32(texture.mipLevels) ||
            !payload.U32(texture.arrayLayers) ||
            !payload.U64(elementCount) ||
            elementCount > std::numeric_limits<size_t>::max() ||
            !payload.Bytes(Hash::RVX_SHA256_DIGEST_SIZE, digestBytes) ||
            elementCount > payload.Remaining() / sizeof(uint16) ||
            (local && (!IsVolumeExtent(texture.width, texture.height) ||
                       texture.mipLevels != 1 || texture.arrayLayers != 1 || cubemap != 0 ||
                       elementCount != static_cast<uint64>(texture.width) * texture.height * 4)))
        {
            outError = "Cooked environment texture metadata is invalid";
            return false;
        }
        texture.role = static_cast<CookedEnvironmentTextureRole>(role);
        texture.cubemap = cubemap != 0;
        std::copy(digestBytes.begin(), digestBytes.end(),
                  texture.contentHash.begin());
        texture.rgba16f.resize(static_cast<size_t>(elementCount));
        for (uint16& value : texture.rgba16f)
        {
            if (!payload.U16(value))
            {
                outError = "Cooked environment texture payload is truncated";
                return false;
            }
        }
        // The atlas hash and its semantic layout are checked together by parsed.IsValid.
        if (!local && (!texture.IsValid(outError) || IsZeroDigest(texture.contentHash) ||
                       HashHalfPayload(texture.rgba16f) != texture.contentHash))
        {
            if (outError.empty())
                outError = "Cooked environment texture content hash mismatch";
            return false;
        }
    }
    if (payload.Remaining() != 0)
    {
        outError = "Cooked environment payload has trailing bytes";
        return false;
    }
    parsed.payloadHash = payloadHash;
    if (!parsed.IsValid(outError) || IsZeroDigest(parsed.payloadHash))
        return false;

    outArtifact = std::move(parsed);
    outError.clear();
    return true;
}
} // namespace RVX::Resource
