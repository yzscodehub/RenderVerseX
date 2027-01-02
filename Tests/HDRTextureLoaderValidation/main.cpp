#include "AssetImport/HDRTextureLoader.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

using namespace RVX;
using namespace RVX::Resource;

namespace
{
    class ScopedTempFile final
    {
    public:
        explicit ScopedTempFile(std::filesystem::path path)
            : m_path(std::move(path))
        {
        }

        ~ScopedTempFile()
        {
            std::error_code error;
            std::filesystem::remove(m_path, error);
        }

        const std::filesystem::path& Get() const { return m_path; }

    private:
        std::filesystem::path m_path;
    };

    std::filesystem::path MakeUniqueTempHDRPath(const std::string& stem)
    {
        static uint32 sequence = 0;
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        return std::filesystem::temp_directory_path() /
               (stem + "_" + std::to_string(ticks) + "_" + std::to_string(sequence++) + ".hdr");
    }

    void WriteRGBE(std::ofstream& out, float r, float g, float b)
    {
        const float maxComponent = std::max({r, g, b});
        uint8_t rgbe[4] = {};
        if (maxComponent > 0.0f)
        {
            int exponent = 0;
            const float mantissa = std::frexp(maxComponent, &exponent);
            const float scale = mantissa * 256.0f / maxComponent;
            rgbe[0] = static_cast<uint8_t>(std::clamp(r * scale, 0.0f, 255.0f));
            rgbe[1] = static_cast<uint8_t>(std::clamp(g * scale, 0.0f, 255.0f));
            rgbe[2] = static_cast<uint8_t>(std::clamp(b * scale, 0.0f, 255.0f));
            rgbe[3] = static_cast<uint8_t>(exponent + 128);
        }

        out.write(reinterpret_cast<const char*>(rgbe), sizeof(rgbe));
    }

    bool WriteTinyHDRFixture(const std::filesystem::path& outputPath, float scale)
    {
        std::filesystem::create_directories(outputPath.parent_path());

        std::ofstream out(outputPath, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            return false;
        }

        constexpr uint32 width = 4;
        constexpr uint32 height = 2;
        out << "#?RADIANCE\n";
        out << "FORMAT=32-bit_rle_rgbe\n";
        out << "\n";
        out << "-Y " << height << " +X " << width << "\n";

        for (uint32 y = 0; y < height; ++y)
        {
            for (uint32 x = 0; x < width; ++x)
            {
                const float u = static_cast<float>(x) / static_cast<float>(width - 1u);
                const float v = static_cast<float>(y) / static_cast<float>(height - 1u);
                WriteRGBE(out,
                          scale * (0.15f + u * 1.20f),
                          scale * (0.35f + v * 1.10f),
                          scale * (0.55f + (1.0f - u) * 0.70f));
            }
        }

        return out.good();
    }

    CubemapFaces MakeNonUniformCubemap(uint32 size)
    {
        CubemapFaces faces;
        faces.faceSize = size;

        for (int face = 0; face < CubemapFaces::FACE_COUNT; ++face)
        {
            std::vector<float>& data = faces.faces[face];
            data.resize(static_cast<size_t>(size) * static_cast<size_t>(size) * 4u);

            for (uint32 y = 0; y < size; ++y)
            {
                for (uint32 x = 0; x < size; ++x)
                {
                    const size_t offset = (static_cast<size_t>(y) * size + x) * 4u;
                    data[offset + 0] = 0.1f + static_cast<float>(face) * 0.3f + static_cast<float>(x) * 0.11f;
                    data[offset + 1] = 0.2f + static_cast<float>(face) * 0.17f + static_cast<float>(y) * 0.13f;
                    data[offset + 2] = 0.3f + static_cast<float>(face) * 0.07f + static_cast<float>(x + y) * 0.05f;
                    data[offset + 3] = 1.0f;
                }
            }
        }

        return faces;
    }

    void ExpectFiniteCubemap(const CubemapFaces& faces)
    {
        EXPECT_GT(faces.faceSize, 0u);
        for (const std::vector<float>& faceData : faces.faces)
        {
            ASSERT_FALSE(faceData.empty());
            for (float value : faceData)
            {
                EXPECT_TRUE(std::isfinite(value));
            }
        }
    }

    void ExpectFiniteMipChain(const std::vector<CubemapFaces>& mipChain)
    {
        ASSERT_FALSE(mipChain.empty());
        for (const CubemapFaces& faces : mipChain)
        {
            ExpectFiniteCubemap(faces);
        }
    }

    void ExpectPreparedTexture(TextureResource* texture)
    {
        ASSERT_NE(nullptr, texture);
        EXPECT_FALSE(texture->IsLoaded());
        EXPECT_FALSE(texture->GetData().empty());
    }

    void ExpectPreparedIBL(const IBLData& ibl)
    {
        ExpectPreparedTexture(ibl.environmentMap);
        ExpectPreparedTexture(ibl.irradianceMap);
        ExpectPreparedTexture(ibl.prefilteredMap);
        ExpectPreparedTexture(ibl.brdfLUT);
    }

    void DeleteIBL(const IBLData& ibl)
    {
        delete ibl.environmentMap;
        delete ibl.irradianceMap;
        delete ibl.prefilteredMap;
        delete ibl.brdfLUT;
    }

    bool CubemapDiffers(const CubemapFaces& a, const CubemapFaces& b)
    {
        if (a.faceSize != b.faceSize)
            return true;

        for (int face = 0; face < CubemapFaces::FACE_COUNT; ++face)
        {
            const std::vector<float>& left = a.faces[face];
            const std::vector<float>& right = b.faces[face];
            if (left.size() != right.size())
                return true;

            for (size_t i = 0; i < left.size(); ++i)
            {
                if (std::abs(left[i] - right[i]) > 1.0e-5f)
                    return true;
            }
        }

        return false;
    }

    float DecodeHalf(uint16_t half)
    {
        const uint32 sign = static_cast<uint32>(half & 0x8000u) << 16;
        const uint32 exp = (half >> 10) & 0x1Fu;
        const uint32 mant = half & 0x03FFu;

        uint32 bits = 0;
        if (exp == 0)
        {
            if (mant == 0)
            {
                bits = sign;
            }
            else
            {
                uint32 normalizedMant = mant;
                int32 exponent = -14;
                while ((normalizedMant & 0x0400u) == 0)
                {
                    normalizedMant <<= 1;
                    --exponent;
                }
                normalizedMant &= 0x03FFu;
                bits = sign |
                       (static_cast<uint32>(exponent + 127) << 23) |
                       (normalizedMant << 13);
            }
        }
        else if (exp == 31)
        {
            bits = sign | 0x7F800000u | (mant << 13);
        }
        else
        {
            bits = sign |
                   ((exp - 15u + 127u) << 23) |
                   (mant << 13);
        }

        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    std::array<float, 4> DecodeBRDFPixel(const TextureResource& texture, uint32 x, uint32 y)
    {
        const std::vector<uint8_t>& data = texture.GetData();
        const uint32 width = texture.GetWidth();
        const size_t offset = (static_cast<size_t>(y) * width + x) * 4u * sizeof(uint16_t);
        EXPECT_LE(offset + 4u * sizeof(uint16_t), data.size());

        const auto* halfData = reinterpret_cast<const uint16_t*>(data.data() + offset);
        return {
            DecodeHalf(halfData[0]),
            DecodeHalf(halfData[1]),
            DecodeHalf(halfData[2]),
            DecodeHalf(halfData[3]),
        };
    }

    Vec3 ImportanceSampleGGXReference(float xiX, float xiY, float roughness)
    {
        const float a = roughness * roughness;
        const float phi = 2.0f * 3.14159265358979323846f * xiX;
        const float cosTheta = std::sqrt((1.0f - xiY) / (1.0f + (a * a - 1.0f) * xiY));
        const float sinTheta = std::sqrt(std::max(0.0f, 1.0f - cosTheta * cosTheta));
        const Vec3 h(std::cos(phi) * sinTheta, std::sin(phi) * sinTheta, cosTheta);

        const Vec3 n(0.0f, 0.0f, 1.0f);
        const Vec3 up = Vec3(1.0f, 0.0f, 0.0f);
        const Vec3 tangent = glm::normalize(glm::cross(up, n));
        const Vec3 bitangent = glm::cross(n, tangent);
        return glm::normalize(tangent * h.x + bitangent * h.y + n * h.z);
    }

    float RadicalInverseReference(uint32 bits)
    {
        bits = (bits << 16u) | (bits >> 16u);
        bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
        bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
        bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
        bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
        return static_cast<float>(bits) * 2.3283064365386963e-10f;
    }

    float GeometrySchlickGGXReference(float nDot, float roughness)
    {
        const float alpha = roughness * roughness;
        const float k = alpha * 0.5f;
        return nDot / std::max(nDot * (1.0f - k) + k, 1.0e-6f);
    }

    std::array<float, 2> IntegrateBRDFReference(uint32 resolution, uint32 samples, uint32 x, uint32 y)
    {
        const float nDotV = static_cast<float>(x + 1u) / static_cast<float>(resolution);
        const float roughness = static_cast<float>(y + 1u) / static_cast<float>(resolution);
        const Vec3 V(std::sqrt(std::max(0.0f, 1.0f - nDotV * nDotV)), 0.0f, nDotV);

        float a = 0.0f;
        float b = 0.0f;
        const uint32 sampleCount = std::max(1u, samples);
        for (uint32 i = 0; i < sampleCount; ++i)
        {
            const float xiX = static_cast<float>(i) / static_cast<float>(sampleCount);
            const float xiY = RadicalInverseReference(i);
            const Vec3 H = ImportanceSampleGGXReference(xiX, xiY, roughness);
            const Vec3 L = glm::normalize(2.0f * glm::dot(V, H) * H - V);

            const float nDotL = std::max(L.z, 0.0f);
            const float nDotH = std::max(H.z, 0.0f);
            const float vDotH = std::max(glm::dot(V, H), 0.0f);
            if (nDotL > 0.0f)
            {
                const float g = GeometrySchlickGGXReference(nDotV, roughness) *
                                GeometrySchlickGGXReference(nDotL, roughness);
                const float gVis = (g * vDotH) / std::max(nDotH * nDotV, 1.0e-6f);
                const float fc = std::pow(1.0f - vDotH, 5.0f);
                a += (1.0f - fc) * gVis;
                b += fc * gVis;
            }
        }

        return {a / static_cast<float>(sampleCount), b / static_cast<float>(sampleCount)};
    }

    std::array<float, 2> IntegrateBRDFSimplifiedReference(uint32 resolution, uint32 samples, uint32 x, uint32 y)
    {
        const float nDotV = static_cast<float>(x + 1u) / static_cast<float>(resolution);
        const float roughness = static_cast<float>(y + 1u) / static_cast<float>(resolution);
        const Vec3 V(std::sqrt(std::max(0.0f, 1.0f - nDotV * nDotV)), 0.0f, nDotV);

        float a = 0.0f;
        float b = 0.0f;
        const uint32 sampleCount = std::max(1u, samples);
        for (uint32 i = 0; i < sampleCount; ++i)
        {
            const float xiX = static_cast<float>(i) / static_cast<float>(sampleCount);
            const float xiY = RadicalInverseReference(i);
            const Vec3 H = ImportanceSampleGGXReference(xiX, xiY, roughness);
            const Vec3 L = glm::normalize(2.0f * glm::dot(V, H) * H - V);

            const float nDotL = std::max(L.z, 0.0f);
            const float nDotH = std::max(H.z, 0.0f);
            const float vDotH = std::max(glm::dot(V, H), 0.0f);
            if (nDotL > 0.0f)
            {
                const float g = nDotL * nDotV;
                const float gVis = (g * vDotH) / (nDotH * nDotV + 0.0001f);
                const float fc = std::pow(1.0f - vDotH, 5.0f);
                a += (1.0f - fc) * gVis;
                b += fc * gVis;
            }
        }

        return {a / static_cast<float>(sampleCount), b / static_cast<float>(sampleCount)};
    }
} // namespace

TEST(HDRTextureLoaderValidation, QualityProfileResolutionPolicyLivesInResource)
{
    struct ExpectedProfile
    {
        HDRIBLQualityProfile profile;
        uint32 cubemapResolution;
        uint32 irradianceResolution;
        uint32 prefilteredResolution;
        uint32 prefilteredMipLevels;
        uint32 brdfLUTResolution;
        uint32 convolutionSamples;
    };

    constexpr ExpectedProfile expectedProfiles[] = {
        {HDRIBLQualityProfile::Validation, 8, 2, 8, 4, 8, 16},
        {HDRIBLQualityProfile::Low, 32, 8, 32, 5, 32, 64},
        {HDRIBLQualityProfile::Default, 64, 16, 64, 6, 64, 128},
        {HDRIBLQualityProfile::High, 128, 32, 128, 7, 128, 256}};

    for (const ExpectedProfile& expected : expectedProfiles)
    {
        const HDRLoadOptions options = ResolveHDRIBLQualityProfile(
            expected.profile, 1.25f, true);
        EXPECT_TRUE(options.generateCubemap);
        EXPECT_TRUE(options.generateIBL);
        EXPECT_EQ(expected.cubemapResolution, options.cubemapResolution);
        EXPECT_EQ(expected.irradianceResolution,
                  options.irradianceResolution);
        EXPECT_EQ(expected.prefilteredResolution,
                  options.prefilteredResolution);
        EXPECT_EQ(expected.prefilteredMipLevels,
                  options.prefilteredMipLevels);
        EXPECT_EQ(expected.brdfLUTResolution, options.brdfLUTResolution);
        EXPECT_EQ(expected.convolutionSamples, options.convolutionSamples);
        EXPECT_FLOAT_EQ(1.25f, options.exposure);
        EXPECT_TRUE(options.applyGamma);
    }
}

TEST(HDRTextureLoaderValidation, ConstantEnvironmentProducesPiTimesRadianceIrradiance)
{
    constexpr float pi = 3.14159265358979323846f;
    const std::array radiances = {
        std::array{0.0f, 0.0f, 0.0f},
        std::array{0.25f, 1.0f, 4.0f}};
    HDRTextureLoader loader;
    for (const auto& radiance : radiances)
    {
        CubemapFaces environment;
        environment.faceSize = 4;
        for (auto& face : environment.faces)
        {
            for (uint32 texel = 0; texel < 16; ++texel)
            {
                face.insert(face.end(), {radiance[0], radiance[1], radiance[2], 1.0f});
            }
        }

        // This is true irradiance, not the Lambertian-convolved radiance E/PI.
        // Its integral is PI*L for every normal.
        const CubemapFaces irradiance = loader.GenerateIrradianceMap(environment, 2);
        ASSERT_EQ(2u, irradiance.faceSize);
        for (const auto& face : irradiance.faces)
        {
            ASSERT_EQ(16u, face.size());
            for (size_t texel = 0; texel < face.size(); texel += 4)
            {
                for (size_t channel = 0; channel < radiance.size(); ++channel)
                {
                    EXPECT_NEAR(pi * radiance[channel], face[texel + channel], 1.0e-5f) << channel;
                }
                EXPECT_FLOAT_EQ(1.0f, face[texel + 3]);
            }
        }
    }
}

TEST(HDRTextureLoaderValidation, SmallBrightSunLightsEveryNormalByItsCosine)
{
    // One bright texel in the middle of the upward face.
    constexpr uint32 size = 64;
    constexpr float radiance = 10000.0f;
    CubemapFaces environment;
    environment.faceSize = size;
    for (auto& face : environment.faces)
    {
        face.assign(size_t{size} * size * 4, 0.0f);
    }
    environment.faces[CubemapFaces::PositiveY][(size / 2 * size + size / 2) * 4] = radiance;
    const float fullLight = radiance * 4.0f / static_cast<float>(size * size);

    HDRTextureLoader loader;
    constexpr uint32 outputSize = 16;
    const CubemapFaces irradiance = loader.GenerateIrradianceMap(environment, outputSize);
    for (int face = 0; face < CubemapFaces::FACE_COUNT; ++face)
    {
        for (uint32 y = 0; y < outputSize; ++y)
        {
            for (uint32 x = 0; x < outputSize; ++x)
            {
                const float u = (static_cast<float>(x) + 0.5f) / outputSize * 2.0f - 1.0f;
                const float v = (static_cast<float>(y) + 0.5f) / outputSize * 2.0f - 1.0f;
                const float length = std::sqrt(1.0f + u * u + v * v);
                // On a side face v points down. The sun is straight up.
                const float cosine = face == CubemapFaces::PositiveY   ? 1.0f / length
                                     : face == CubemapFaces::NegativeY ? 0.0f
                                                                       : std::max(0.0f, -v / length);
                EXPECT_NEAR(irradiance.faces[face][(y * outputSize + x) * 4], fullLight * cosine, fullLight * 0.05f)
                    << "face=" << face << " x=" << x << " y=" << y;
            }
        }
    }
}

TEST(HDRTextureLoaderValidation, SmallSunKeepsItsEnergyAtEveryCubemapSize)
{
    // A dark sky with a 4x4 pixel sun that most single samples would miss.
    constexpr uint32 width = 1024;
    constexpr uint32 height = 512;
    constexpr float radiance = 50000.0f;
    std::vector<float> sky(size_t{width} * height * 4, 0.0f);
    double expected = 0.0;
    for (uint32 y = 130; y < 134; ++y)
    {
        for (uint32 x = 400; x < 404; ++x)
        {
            sky[(size_t{y} * width + x) * 4] = radiance;
            const double elevation = (0.5 - (y + 0.5) / height) * glm::pi<double>();
            expected += radiance * std::cos(elevation) * (glm::pi<double>() / height) *
                        (glm::two_pi<double>() / width);
        }
    }

    HDRTextureLoader loader;
    for (const uint32 size : {16u, 64u, 128u, 256u})
    {
        const CubemapFaces cubemap = loader.EquirectangularToCubemap(sky.data(), width, height, size);
        double actual = 0.0;
        for (const auto& face : cubemap.faces)
        {
            for (uint32 y = 0; y < size; ++y)
            {
                for (uint32 x = 0; x < size; ++x)
                {
                    const double u = (x + 0.5) / size * 2.0 - 1.0;
                    const double v = (y + 0.5) / size * 2.0 - 1.0;
                    actual += face[(size_t{y} * size + x) * 4] * 4.0 / (size * size) /
                              std::pow(1.0 + u * u + v * v, 1.5);
                }
            }
        }
        EXPECT_NEAR(actual, expected, expected * 0.1) << size;
    }
}

TEST(HDRTextureLoaderValidation, PrefilteredMapHandlesZeroSamplesAndOneMip)
{
    HDRTextureLoader loader;
    const CubemapFaces envMap = MakeNonUniformCubemap(4);

    const std::vector<CubemapFaces> mipChain = loader.GeneratePrefilteredMap(envMap, 4, 1, 0);

    ASSERT_EQ(1u, mipChain.size());
    EXPECT_EQ(4u, mipChain[0].faceSize);
    ExpectFiniteMipChain(mipChain);
}

TEST(HDRTextureLoaderValidation, PrefilteredMapReturnsRequestedFiniteMipCount)
{
    HDRTextureLoader loader;
    const CubemapFaces envMap = MakeNonUniformCubemap(4);

    const std::vector<CubemapFaces> mipChain = loader.GeneratePrefilteredMap(envMap, 4, 3, 1);

    ASSERT_EQ(3u, mipChain.size());
    EXPECT_EQ(4u, mipChain[0].faceSize);
    EXPECT_EQ(2u, mipChain[1].faceSize);
    EXPECT_EQ(1u, mipChain[2].faceSize);
    ExpectFiniteMipChain(mipChain);
}

TEST(HDRTextureLoaderValidation, BRDFLUTClampsZeroSamplesAndKeepsMetadata)
{
    HDRTextureLoader loader;
    TextureResource* brdfLUT = loader.GenerateBRDFLUT(4, 0);

    ASSERT_NE(nullptr, brdfLUT);
    EXPECT_FALSE(brdfLUT->IsLoaded());
    EXPECT_EQ(TextureFormat::RGBA16F, brdfLUT->GetFormat());
    EXPECT_EQ(4u, brdfLUT->GetWidth());
    EXPECT_EQ(4u, brdfLUT->GetHeight());
    EXPECT_EQ(1u, brdfLUT->GetMipLevels());
    EXPECT_FALSE(brdfLUT->IsSRGB());
    EXPECT_FALSE(brdfLUT->GetData().empty());

    delete brdfLUT;
}

TEST(HDRTextureLoaderValidation, BRDFLUTCacheKeyIncludesResolutionAndSamples)
{
    HDRTextureLoader loader;
    TextureResource* first = loader.GenerateBRDFLUT(4, 1);
    TextureResource* sameKey = loader.GenerateBRDFLUT(4, 1);
    TextureResource* differentResolution = loader.GenerateBRDFLUT(8, 1);
    TextureResource* differentSamples = loader.GenerateBRDFLUT(4, 2);

    ASSERT_NE(nullptr, first);
    ASSERT_NE(nullptr, sameKey);
    ASSERT_NE(nullptr, differentResolution);
    ASSERT_NE(nullptr, differentSamples);
    ExpectPreparedTexture(first);
    ExpectPreparedTexture(sameKey);
    ExpectPreparedTexture(differentResolution);
    ExpectPreparedTexture(differentSamples);

    EXPECT_EQ(first->GetId(), sameKey->GetId());
    EXPECT_EQ(first->GetPath(), sameKey->GetPath());
    EXPECT_NE(first->GetId(), differentResolution->GetId());
    EXPECT_NE(first->GetId(), differentSamples->GetId());
    EXPECT_NE(first->GetPath(), differentResolution->GetPath());
    EXPECT_NE(first->GetPath(), differentSamples->GetPath());
    EXPECT_EQ(4u, first->GetWidth());
    EXPECT_EQ(8u, differentResolution->GetWidth());

    delete first;
    delete sameKey;
    delete differentResolution;
    delete differentSamples;
}

TEST(HDRTextureLoaderValidation, LoadIBLCacheKeyIncludesPathAndOptionsAndKeepsResourcesPrepared)
{
    const ScopedTempFile firstFile(MakeUniqueTempHDRPath("rvx_hdr_ibl_first"));
    const ScopedTempFile secondFile(MakeUniqueTempHDRPath("rvx_hdr_ibl_second"));
    ASSERT_TRUE(WriteTinyHDRFixture(firstFile.Get(), 1.0f));
    ASSERT_TRUE(WriteTinyHDRFixture(secondFile.Get(), 1.0f));

    HDRTextureLoader loader;
    HDRLoadOptions options;
    options.cubemapResolution = 4;
    options.irradianceResolution = 2;
    options.prefilteredResolution = 4;
    options.prefilteredMipLevels = 3;
    options.brdfLUTResolution = 4;
    options.convolutionSamples = 1;
    options.exposure = 1.0f;

    const IBLData first = loader.LoadIBL(firstFile.Get().string(), options);
    const IBLData cached = loader.LoadIBL(firstFile.Get().string(), options);

    ASSERT_TRUE(first.IsValid());
    ASSERT_TRUE(cached.IsValid());
    ExpectPreparedIBL(first);
    ExpectPreparedIBL(cached);
    EXPECT_EQ(first.environmentMap->GetId(), cached.environmentMap->GetId());
    EXPECT_EQ(first.irradianceMap->GetId(), cached.irradianceMap->GetId());
    EXPECT_EQ(first.prefilteredMap->GetId(), cached.prefilteredMap->GetId());
    EXPECT_EQ(first.brdfLUT->GetId(), cached.brdfLUT->GetId());
    EXPECT_EQ(first.environmentMap->GetPath(), cached.environmentMap->GetPath());
    EXPECT_EQ(first.irradianceMap->GetPath(), cached.irradianceMap->GetPath());
    EXPECT_EQ(first.prefilteredMap->GetPath(), cached.prefilteredMap->GetPath());
    EXPECT_EQ(first.brdfLUT->GetPath(), cached.brdfLUT->GetPath());
    EXPECT_EQ(3u, first.prefilteredMipLevels);
    EXPECT_EQ(first.prefilteredMap->GetMipLevels(), first.prefilteredMipLevels);

    HDRLoadOptions changedOptions = options;
    changedOptions.cubemapResolution = 8;
    changedOptions.irradianceResolution = 3;
    changedOptions.prefilteredResolution = 8;
    changedOptions.prefilteredMipLevels = 2;
    changedOptions.brdfLUTResolution = 5;
    changedOptions.convolutionSamples = 2;
    changedOptions.exposure = 2.0f;

    const IBLData changed = loader.LoadIBL(firstFile.Get().string(), changedOptions);
    ASSERT_TRUE(changed.IsValid());
    ExpectPreparedIBL(changed);
    EXPECT_NE(first.environmentMap->GetId(), changed.environmentMap->GetId());
    EXPECT_NE(first.irradianceMap->GetId(), changed.irradianceMap->GetId());
    EXPECT_NE(first.prefilteredMap->GetId(), changed.prefilteredMap->GetId());
    EXPECT_NE(first.brdfLUT->GetId(), changed.brdfLUT->GetId());
    EXPECT_NE(first.environmentMap->GetPath(), changed.environmentMap->GetPath());
    EXPECT_NE(first.irradianceMap->GetPath(), changed.irradianceMap->GetPath());
    EXPECT_NE(first.prefilteredMap->GetPath(), changed.prefilteredMap->GetPath());
    EXPECT_NE(first.brdfLUT->GetPath(), changed.brdfLUT->GetPath());
    EXPECT_EQ(2u, changed.prefilteredMipLevels);
    EXPECT_EQ(changed.prefilteredMap->GetMipLevels(), changed.prefilteredMipLevels);

    const IBLData differentPath = loader.LoadIBL(secondFile.Get().string(), options);
    ASSERT_TRUE(differentPath.IsValid());
    ExpectPreparedIBL(differentPath);
    EXPECT_NE(first.environmentMap->GetId(), differentPath.environmentMap->GetId());
    EXPECT_NE(first.irradianceMap->GetId(), differentPath.irradianceMap->GetId());
    EXPECT_NE(first.prefilteredMap->GetId(), differentPath.prefilteredMap->GetId());
    EXPECT_EQ(first.brdfLUT->GetId(), differentPath.brdfLUT->GetId());
    EXPECT_NE(first.environmentMap->GetPath(), differentPath.environmentMap->GetPath());
    EXPECT_NE(first.irradianceMap->GetPath(), differentPath.irradianceMap->GetPath());
    EXPECT_NE(first.prefilteredMap->GetPath(), differentPath.prefilteredMap->GetPath());
    EXPECT_EQ(first.brdfLUT->GetPath(), differentPath.brdfLUT->GetPath());

    DeleteIBL(first);
    DeleteIBL(cached);
    DeleteIBL(changed);
    DeleteIBL(differentPath);
}

TEST(HDRTextureLoaderValidation, BRDFLUTDataChannelsAreFiniteAndPacked)
{
    HDRTextureLoader loader;
    TextureResource* brdfLUT = loader.GenerateBRDFLUT(8, 16);

    ASSERT_NE(nullptr, brdfLUT);
    const std::vector<uint8_t>& data = brdfLUT->GetData();
    ASSERT_EQ(data.size(), static_cast<size_t>(8u * 8u * 4u * sizeof(uint16_t)));

    for (uint32 y = 0; y < brdfLUT->GetHeight(); ++y)
    {
        for (uint32 x = 0; x < brdfLUT->GetWidth(); ++x)
        {
            const std::array<float, 4> pixel = DecodeBRDFPixel(*brdfLUT, x, y);
            EXPECT_TRUE(std::isfinite(pixel[0]));
            EXPECT_TRUE(std::isfinite(pixel[1]));
            EXPECT_GE(pixel[0], 0.0f);
            EXPECT_GE(pixel[1], 0.0f);
            EXPECT_NEAR(pixel[2], 0.0f, 0.0001f);
            EXPECT_NEAR(pixel[3], 1.0f, 0.0001f);
        }
    }

    delete brdfLUT;
}

TEST(HDRTextureLoaderValidation, BRDFLUTMatchesSmithGGXSplitSumReference)
{
    constexpr uint32 kResolution = 16;
    constexpr uint32 kSamples = 64;
    HDRTextureLoader loader;
    TextureResource* brdfLUT = loader.GenerateBRDFLUT(kResolution, kSamples);

    ASSERT_NE(nullptr, brdfLUT);

    struct Sample
    {
        uint32 x;
        uint32 y;
    };

    const Sample samples[] = {
        {0, 0},   // grazing, low roughness: strongly separates Smith GGX from the old simplified term
        {1, 2},
        {5, 4},
        {10, 8},
        {15, 15},
    };

    bool oldSimplifiedWouldDiffer = false;
    for (const Sample& sample : samples)
    {
        const std::array<float, 4> actual = DecodeBRDFPixel(*brdfLUT, sample.x, sample.y);
        const std::array<float, 2> expected =
            IntegrateBRDFReference(kResolution, kSamples, sample.x, sample.y);
        const std::array<float, 2> oldSimplified =
            IntegrateBRDFSimplifiedReference(kResolution, kSamples, sample.x, sample.y);

        EXPECT_NEAR(actual[0], expected[0], 0.0025f)
            << "BRDF LUT A mismatch at " << sample.x << "," << sample.y;
        EXPECT_NEAR(actual[1], expected[1], 0.0025f)
            << "BRDF LUT B mismatch at " << sample.x << "," << sample.y;

        if (std::abs(oldSimplified[0] - expected[0]) > 0.01f ||
            std::abs(oldSimplified[1] - expected[1]) > 0.01f)
        {
            oldSimplifiedWouldDiffer = true;
        }
    }

    EXPECT_TRUE(oldSimplifiedWouldDiffer)
        << "Reference samples should prove the old simplified visibility term would fail";

    delete brdfLUT;
}
