/** @file HDRImageBasedLighting.cpp @brief Turns a sky image into cubemaps for diffuse and specular light. */

#include "AssetImport/HDRTextureLoader.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace RVX::Resource
{
    namespace
    {
        constexpr float PI = 3.14159265358979323846f;
        constexpr float TWO_PI = 2.0f * PI;
        constexpr float HALF_PI = PI / 2.0f;

        bool IsCancellationRequested(const HDRTextureLoader::CancellationPredicate& cancellationRequested)
        {
            return cancellationRequested && cancellationRequested();
        }

        Vec3 SampleCubemapNearest(const CubemapFaces& envMap, const Vec3& direction)
        {
            if (envMap.faceSize == 0)
            {
                return Vec3(0.0f);
            }

            const Vec3 sampleVec = glm::normalize(direction);
            const float maxAxis = std::max({std::abs(sampleVec.x), std::abs(sampleVec.y), std::abs(sampleVec.z)});

            if (maxAxis <= 0.0f || !std::isfinite(maxAxis))
            {
                return Vec3(0.0f);
            }

            int sampleFace = 0;
            float sc = 0.0f;
            float tc = 0.0f;
            float ma = 1.0f;

            if (sampleVec.x > 0.0f && std::abs(sampleVec.x) >= maxAxis)
            {
                sampleFace = CubemapFaces::PositiveX;
                sc = -sampleVec.z;
                tc = -sampleVec.y;
                ma = sampleVec.x;
            }
            else if (sampleVec.x < 0.0f && std::abs(sampleVec.x) >= maxAxis)
            {
                sampleFace = CubemapFaces::NegativeX;
                sc = sampleVec.z;
                tc = -sampleVec.y;
                ma = -sampleVec.x;
            }
            else if (sampleVec.y > 0.0f && std::abs(sampleVec.y) >= maxAxis)
            {
                sampleFace = CubemapFaces::PositiveY;
                sc = sampleVec.x;
                tc = sampleVec.z;
                ma = sampleVec.y;
            }
            else if (sampleVec.y < 0.0f && std::abs(sampleVec.y) >= maxAxis)
            {
                sampleFace = CubemapFaces::NegativeY;
                sc = sampleVec.x;
                tc = -sampleVec.z;
                ma = -sampleVec.y;
            }
            else if (sampleVec.z > 0.0f && std::abs(sampleVec.z) >= maxAxis)
            {
                sampleFace = CubemapFaces::PositiveZ;
                sc = sampleVec.x;
                tc = -sampleVec.y;
                ma = sampleVec.z;
            }
            else
            {
                sampleFace = CubemapFaces::NegativeZ;
                sc = -sampleVec.x;
                tc = -sampleVec.y;
                ma = -sampleVec.z;
            }

            const std::vector<float>& faceData = envMap.faces[static_cast<size_t>(sampleFace)];
            if (faceData.empty())
            {
                return Vec3(0.0f);
            }

            const float sampleU = 0.5f * (sc / ma + 1.0f);
            const float sampleV = 0.5f * (tc / ma + 1.0f);
            const int px =
                std::clamp(static_cast<int>(sampleU * envMap.faceSize), 0, static_cast<int>(envMap.faceSize) - 1);
            const int py =
                std::clamp(static_cast<int>(sampleV * envMap.faceSize), 0, static_cast<int>(envMap.faceSize) - 1);

            const size_t idx = (static_cast<size_t>(py) * envMap.faceSize + static_cast<size_t>(px)) * 4u;
            if (idx + 2 >= faceData.size())
            {
                return Vec3(0.0f);
            }

            return Vec3(faceData[idx], faceData[idx + 1], faceData[idx + 2]);
        }

        Vec3 SanitizeFiniteColor(const Vec3& color)
        {
            return Vec3(std::isfinite(color.r) ? color.r : 0.0f, std::isfinite(color.g) ? color.g : 0.0f,
                        std::isfinite(color.b) ? color.b : 0.0f);
        }
    } // namespace

    // =========================================================================
    // Equirectangular to Cubemap Conversion
    // =========================================================================

    CubemapFaces HDRTextureLoader::EquirectangularToCubemap(const float* equirectData, uint32_t width, uint32_t height,
                                                            uint32_t cubemapSize,
                                                            const CancellationPredicate& cancellationRequested)
    {
        CubemapFaces result;
        result.faceSize = cubemapSize;
        // A texel in the middle of a face covers this many source pixels along each axis.
        const auto samplesPerAxis =
            std::max(1u,
                     static_cast<uint32_t>(
                         std::ceil(static_cast<float>(width) / (PI * static_cast<float>(std::max(1u, cubemapSize))))));

        for (int face = 0; face < CubemapFaces::FACE_COUNT; ++face)
        {
            if (IsCancellationRequested(cancellationRequested))
            {
                return {};
            }
            result.faces[face].resize(cubemapSize * cubemapSize * 4);

            for (uint32_t y = 0; y < cubemapSize; ++y)
            {
                if (IsCancellationRequested(cancellationRequested))
                {
                    return {};
                }
                for (uint32_t x = 0; x < cubemapSize; ++x)
                {
                    // Average the whole area that this texel covers. A single
                    // sample would hit or miss small bright parts like the sun.
                    std::array<float, 4> sum{};
                    for (uint32_t sample = 0; sample < samplesPerAxis * samplesPerAxis; ++sample)
                    {
                        const uint32_t column = sample % samplesPerAxis;
                        const uint32_t row = sample / samplesPerAxis;
                        const float u = (static_cast<float>(x) + (static_cast<float>(column) + 0.5f) / samplesPerAxis) /
                                cubemapSize * 2.0f -
                            1.0f;
                        const float v = (static_cast<float>(y) + (static_cast<float>(row) + 0.5f) / samplesPerAxis) /
                                cubemapSize * 2.0f -
                            1.0f;
                        const Vec2 uv = DirectionToEquirectangular(
                            glm::normalize(GetCubemapDirection(static_cast<CubemapFaces::Face>(face), u, v)));

                        const float fx = uv.x * (width - 1);
                        const float fy = uv.y * (height - 1);
                        const int x0 = static_cast<int>(fx);
                        const int y0 = static_cast<int>(fy);
                        const int x1 = std::min(x0 + 1, static_cast<int>(width) - 1);
                        const int y1 = std::min(y0 + 1, static_cast<int>(height) - 1);
                        const float tx = fx - x0;
                        const float ty = fy - y0;
                        for (int c = 0; c < 4; ++c)
                        {
                            const float top = equirectData[(y0 * width + x0) * 4 + c] * (1.0f - tx) +
                                equirectData[(y0 * width + x1) * 4 + c] * tx;
                            const float bottom = equirectData[(y1 * width + x0) * 4 + c] * (1.0f - tx) +
                                equirectData[(y1 * width + x1) * 4 + c] * tx;
                            sum[c] += top * (1.0f - ty) + bottom * ty;
                        }
                    }
                    for (size_t c = 0; c < 4; ++c)
                    {
                        result.faces[face][(size_t{y} * cubemapSize + x) * 4 + c] =
                            sum[c] / static_cast<float>(samplesPerAxis * samplesPerAxis);
                    }
                }
            }
        }

        return result;
    }

    Vec3 HDRTextureLoader::GetCubemapDirection(CubemapFaces::Face face, float u, float v) const
    {
        switch (face)
        {
        case CubemapFaces::PositiveX:
            return Vec3(1.0f, -v, -u);
        case CubemapFaces::NegativeX:
            return Vec3(-1.0f, -v, u);
        case CubemapFaces::PositiveY:
            return Vec3(u, 1.0f, v);
        case CubemapFaces::NegativeY:
            return Vec3(u, -1.0f, -v);
        case CubemapFaces::PositiveZ:
            return Vec3(u, -v, 1.0f);
        case CubemapFaces::NegativeZ:
            return Vec3(-u, -v, -1.0f);
        default:
            return Vec3(0.0f);
        }
    }

    Vec2 HDRTextureLoader::DirectionToEquirectangular(const Vec3& dir) const
    {
        float phi = std::atan2(dir.z, dir.x);
        float theta = std::asin(std::clamp(dir.y, -1.0f, 1.0f));

        float u = (phi + PI) / TWO_PI;
        float v = (theta + HALF_PI) / PI;

        return Vec2(u, 1.0f - v); // Flip V for texture coordinates
    }

    // =========================================================================
    // IBL Generation
    // =========================================================================

    CubemapFaces HDRTextureLoader::GenerateIrradianceMap(const CubemapFaces& envMap, uint32_t outputSize,
                                                         const CancellationPredicate& cancellationRequested)
    {
        // Add up every texel, weighted by the solid angle it covers. Random
        // samples would hit or miss a small sun and leave bright spots.
        struct Source
        {
            Vec3 direction;
            Vec3 light;
            float solidAngle;
        };
        // Diffuse light changes slowly, so texels can be averaged first.
        uint32_t step = 1;
        while (envMap.faceSize / step > 32 && envMap.faceSize % (step * 2) == 0)
        {
            step *= 2;
        }
        const uint32_t sourceSize = envMap.faceSize / step;
        std::vector<Source> sources;
        sources.reserve(size_t{CubemapFaces::FACE_COUNT} * sourceSize * sourceSize);
        for (int face = 0; face < CubemapFaces::FACE_COUNT; ++face)
        {
            for (uint32_t y = 0; y < sourceSize; ++y)
            {
                for (uint32_t x = 0; x < sourceSize; ++x)
                {
                    Vec3 sum(0.0f);
                    for (uint32_t row = y * step; row < (y + 1) * step; ++row)
                    {
                        for (uint32_t column = x * step; column < (x + 1) * step; ++column)
                        {
                            const float* texel = &envMap.faces[face][(size_t{row} * envMap.faceSize + column) * 4];
                            sum += Vec3(texel[0], texel[1], texel[2]);
                        }
                    }
                    const float u = (static_cast<float>(x) + 0.5f) / sourceSize * 2.0f - 1.0f;
                    const float v = (static_cast<float>(y) + 0.5f) / sourceSize * 2.0f - 1.0f;
                    const float distanceSquared = 1.0f + u * u + v * v;
                    sources.push_back({glm::normalize(GetCubemapDirection(static_cast<CubemapFaces::Face>(face), u, v)),
                                       sum / static_cast<float>(step * step),
                                       1.0f / (distanceSquared * std::sqrt(distanceSquared))});
                }
            }
        }

        CubemapFaces result;
        result.faceSize = outputSize;
        for (int face = 0; face < CubemapFaces::FACE_COUNT; ++face)
        {
            result.faces[face].resize(size_t{outputSize} * outputSize * 4);
            for (uint32_t y = 0; y < outputSize; ++y)
            {
                if (IsCancellationRequested(cancellationRequested))
                {
                    return {};
                }
                for (uint32_t x = 0; x < outputSize; ++x)
                {
                    const float u = (static_cast<float>(x) + 0.5f) / outputSize * 2.0f - 1.0f;
                    const float v = (static_cast<float>(y) + 0.5f) / outputSize * 2.0f - 1.0f;
                    const Vec3 normal =
                        glm::normalize(GetCubemapDirection(static_cast<CubemapFaces::Face>(face), u, v));

                    glm::dvec3 light(0.0);
                    double weight = 0.0;
                    for (const Source& source : sources)
                    {
                        const float cosine = glm::dot(normal, source.direction);
                        if (cosine > 0.0f)
                        {
                            const double share = static_cast<double>(cosine * source.solidAngle);
                            light += glm::dvec3(source.light) * share;
                            weight += share;
                        }
                    }
                    // Over the hemisphere the cosine adds up to PI.
                    const Vec3 irradiance = SanitizeFiniteColor(weight > 0.0 ? Vec3(light / weight) * PI : Vec3(0.0f));

                    const size_t dstIdx = (size_t{y} * outputSize + x) * 4;
                    result.faces[face][dstIdx] = irradiance.r;
                    result.faces[face][dstIdx + 1] = irradiance.g;
                    result.faces[face][dstIdx + 2] = irradiance.b;
                    result.faces[face][dstIdx + 3] = 1.0f;
                }
            }
        }

        return result;
    }

    std::vector<CubemapFaces> HDRTextureLoader::GeneratePrefilteredMap(
        const CubemapFaces& envMap, uint32_t outputSize, uint32_t numMipLevels, uint32_t numSamples,
        const CancellationPredicate& cancellationRequested)
    {
        std::vector<CubemapFaces> mipChain;
        mipChain.reserve(numMipLevels);
        const uint32_t sampleCount = std::max(1u, numSamples);

        for (uint32_t mip = 0; mip < numMipLevels; ++mip)
        {
            if (IsCancellationRequested(cancellationRequested))
            {
                return {};
            }
            const float roughness =
                numMipLevels > 1 ? static_cast<float>(mip) / static_cast<float>(numMipLevels - 1) : 0.0f;
            const uint32_t mipSize = std::max(1u, outputSize >> mip);

            CubemapFaces mipFaces;
            mipFaces.faceSize = mipSize;

            for (int face = 0; face < CubemapFaces::FACE_COUNT; ++face)
            {
                if (IsCancellationRequested(cancellationRequested))
                {
                    return {};
                }
                mipFaces.faces[face].resize(mipSize * mipSize * 4);

                for (uint32_t y = 0; y < mipSize; ++y)
                {
                    if (IsCancellationRequested(cancellationRequested))
                    {
                        return {};
                    }
                    for (uint32_t x = 0; x < mipSize; ++x)
                    {
                        float u = (static_cast<float>(x) + 0.5f) / mipSize * 2.0f - 1.0f;
                        float v = (static_cast<float>(y) + 0.5f) / mipSize * 2.0f - 1.0f;

                        Vec3 N = glm::normalize(GetCubemapDirection(static_cast<CubemapFaces::Face>(face), u, v));
                        Vec3 R = N;
                        Vec3 V = R;

                        Vec3 prefilteredColor(0.0f);
                        float totalWeight = 0.0f;

                        for (uint32_t i = 0; i < sampleCount; ++i)
                        {
                            if ((i % 16u) == 0u && IsCancellationRequested(cancellationRequested))
                            {
                                return {};
                            }
                            Vec2 xi = Hammersley(i, sampleCount);
                            Vec3 H = ImportanceSampleGGX(xi, N, roughness);
                            Vec3 L = glm::normalize(2.0f * glm::dot(V, H) * H - V);

                            float NdotL = std::max(glm::dot(N, L), 0.0f);
                            if (NdotL > 0.0f)
                            {
                                const Vec3 envColor = SampleCubemapNearest(envMap, L);
                                prefilteredColor += envColor * NdotL;
                                totalWeight += NdotL;
                            }
                        }

                        if (totalWeight > 0.0f && std::isfinite(totalWeight))
                        {
                            prefilteredColor /= totalWeight;
                        }
                        else
                        {
                            prefilteredColor = SampleCubemapNearest(envMap, N);
                        }

                        prefilteredColor = SanitizeFiniteColor(prefilteredColor);

                        size_t dstIdx = (y * mipSize + x) * 4;
                        mipFaces.faces[face][dstIdx] = prefilteredColor.r;
                        mipFaces.faces[face][dstIdx + 1] = prefilteredColor.g;
                        mipFaces.faces[face][dstIdx + 2] = prefilteredColor.b;
                        mipFaces.faces[face][dstIdx + 3] = 1.0f;
                    }
                }
            }

            mipChain.push_back(std::move(mipFaces));
        }

        return mipChain;
    }

    // =========================================================================
    // IBL Helpers
    // =========================================================================

    Vec3 HDRTextureLoader::ImportanceSampleGGX(Vec2 xi, Vec3 N, float roughness) const
    {
        float a = roughness * roughness;

        float phi = TWO_PI * xi.x;
        float cosTheta = std::sqrt((1.0f - xi.y) / (1.0f + (a * a - 1.0f) * xi.y));
        float sinTheta = std::sqrt(1.0f - cosTheta * cosTheta);

        Vec3 H;
        H.x = std::cos(phi) * sinTheta;
        H.y = std::sin(phi) * sinTheta;
        H.z = cosTheta;

        Vec3 up = std::abs(N.z) < 0.999f ? Vec3(0.0f, 0.0f, 1.0f) : Vec3(1.0f, 0.0f, 0.0f);
        Vec3 tangent = glm::normalize(glm::cross(up, N));
        Vec3 bitangent = glm::cross(N, tangent);

        return glm::normalize(tangent * H.x + bitangent * H.y + N * H.z);
    }

    float HDRTextureLoader::RadicalInverse_VdC(uint32_t bits) const
    {
        bits = (bits << 16u) | (bits >> 16u);
        bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
        bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
        bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
        bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
        return static_cast<float>(bits) * 2.3283064365386963e-10f;
    }

    Vec2 HDRTextureLoader::Hammersley(uint32_t i, uint32_t N) const
    {
        return Vec2(static_cast<float>(i) / static_cast<float>(N), RadicalInverse_VdC(i));
    }
} // namespace RVX::Resource
