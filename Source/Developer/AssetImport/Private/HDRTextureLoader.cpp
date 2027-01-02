#include "AssetImport/HDRTextureLoader.h"

#include "Core/Hash/SHA256.h"
#include "Core/Log.h"

#include <stb_image.h>

// Optional: tinyexr for EXR support
#if __has_include(<tinyexr.h>)
    #define TINYEXR_IMPLEMENTATION
    #include <tinyexr.h>
    #define HAS_TINYEXR 1
#else
    #define HAS_TINYEXR 0
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <sstream>

namespace RVX::Resource
{
    HDRLoadOptions ResolveHDRIBLQualityProfile(HDRIBLQualityProfile profile, float exposure, bool applyGamma,
                                               float maxRadiance)
    {
        HDRLoadOptions options;
        options.generateCubemap = true;
        options.generateIBL = true;
        options.applyGamma = applyGamma;
        options.exposure = exposure;
        options.maxRadiance = maxRadiance;

        switch (profile)
        {
            case HDRIBLQualityProfile::Validation:
                options.cubemapResolution = 8;
                options.irradianceResolution = 2;
                options.prefilteredResolution = 8;
                options.prefilteredMipLevels = 4;
                options.brdfLUTResolution = 8;
                options.convolutionSamples = 16;
                break;
            case HDRIBLQualityProfile::Low:
                options.cubemapResolution = 32;
                options.irradianceResolution = 8;
                options.prefilteredResolution = 32;
                options.prefilteredMipLevels = 5;
                options.brdfLUTResolution = 32;
                options.convolutionSamples = 64;
                break;
            case HDRIBLQualityProfile::High:
                options.cubemapResolution = 128;
                options.irradianceResolution = 32;
                options.prefilteredResolution = 128;
                options.prefilteredMipLevels = 7;
                options.brdfLUTResolution = 128;
                options.convolutionSamples = 256;
                break;
            case HDRIBLQualityProfile::Default:
            default:
                options.cubemapResolution = 64;
                options.irradianceResolution = 16;
                options.prefilteredResolution = 64;
                options.prefilteredMipLevels = 6;
                options.brdfLUTResolution = 64;
                options.convolutionSamples = 128;
                break;
        }

        return options;
    }

    // =========================================================================
    // Constants
    // =========================================================================

    static constexpr float PI = 3.14159265358979323846f;
    static constexpr float TWO_PI = 2.0f * PI;
    static constexpr float HALF_PI = PI / 2.0f;

    namespace
    {
        class GeneratedHDRTextureResource final : public TextureResource
        {
        public:
            void MarkLoaded()
            {
                NotifyLoaded();
            }
        };

        bool IsCancellationRequested(const HDRTextureLoader::CancellationPredicate& cancellationRequested)
        {
            return cancellationRequested && cancellationRequested();
        }

        void DiscardIBLData(IBLData& ibl)
        {
            // IBLData intentionally carries raw pointers for the legacy API.
            // Adopt every completed texture before clearing the structure so a
            // cancelled prepare-only bake cannot leak a partial dependency.
            TextureHandle environment(ibl.environmentMap);
            TextureHandle irradiance(ibl.irradianceMap);
            TextureHandle prefiltered(ibl.prefilteredMap);
            TextureHandle brdfLUT(ibl.brdfLUT);
            ibl = {};
        }

        /** Scales the whole pixel down, which keeps its color. */
        void LimitRadiance(std::vector<float>& pixels, float maxRadiance)
        {
            if (maxRadiance <= 0.0f)
            {
                return;
            }
            for (size_t pixel = 0; pixel + 3 < pixels.size(); pixel += 4)
            {
                const float brightest = std::max({pixels[pixel], pixels[pixel + 1], pixels[pixel + 2]});
                if (brightest > maxRadiance)
                {
                    for (size_t channel = 0; channel < 3; ++channel)
                    {
                        pixels[pixel + channel] *= maxRadiance / brightest;
                    }
                }
            }
        }

        float SanitizeFiniteNonNegative(float value)
        {
            return std::isfinite(value) ? std::max(0.0f, value) : 0.0f;
        }

        float GeometrySchlickGGX(float nDot, float roughness)
        {
            const float alpha = roughness * roughness;
            const float k = alpha * 0.5f;
            return nDot / std::max(nDot * (1.0f - k) + k, 1.0e-6f);
        }

        float GeometrySmithIBL(float nDotV, float nDotL, float roughness)
        {
            return GeometrySchlickGGX(nDotV, roughness) * GeometrySchlickGGX(nDotL, roughness);
        }

        uint16_t FloatToHalfBits(float value)
        {
            const float sanitized = SanitizeFiniteNonNegative(value);
            if (sanitized == 0.0f)
            {
                return 0;
            }

            uint32_t bits = 0;
            std::memcpy(&bits, &sanitized, sizeof(bits));
            const uint16_t sign = static_cast<uint16_t>((bits >> 16) & 0x8000u);
            int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
            uint32_t mant = bits & 0x007FFFFFu;

            if (exp <= 0)
            {
                if (exp < -10)
                {
                    return sign;
                }

                mant |= 0x00800000u;
                const uint32_t shift = static_cast<uint32_t>(14 - exp);
                uint16_t half = static_cast<uint16_t>(mant >> shift);
                if ((mant >> (shift - 1u)) & 1u)
                {
                    ++half;
                }
                return static_cast<uint16_t>(sign | half);
            }

            if (exp >= 31)
            {
                return static_cast<uint16_t>(sign | 0x7C00u);
            }

            uint16_t half = static_cast<uint16_t>(sign |
                                                  (static_cast<uint16_t>(exp) << 10) |
                                                  static_cast<uint16_t>(mant >> 13));
            if (mant & 0x00001000u)
            {
                ++half;
            }
            return half;
        }

        void AppendFloatOption(std::ostringstream& stream, const char* name, float value)
        {
            stream << '|' << name << '=';
            if (std::isfinite(value))
            {
                stream << std::setprecision(std::numeric_limits<float>::max_digits10) << value;
            }
            else
            {
                stream << "nonfinite";
            }
        }

        void AppendBoolOption(std::ostringstream& stream, const char* name, bool value)
        {
            stream << '|' << name << '=' << (value ? 1 : 0);
        }

        std::string BuildHDREquirectCacheKey(const std::string& absolutePath,
                                             const HDRLoadOptions& options)
        {
            std::ostringstream stream;
            stream << "hdr_equirect_v1|path=" << absolutePath;
            AppendBoolOption(stream, "applyGamma", options.applyGamma);
            AppendFloatOption(stream, "exposure", options.exposure);
            AppendFloatOption(stream, "maxRadiance", options.maxRadiance);
            return stream.str();
        }

        std::string BuildHDRCubemapCacheKey(const std::string& absolutePath,
                                            const HDRLoadOptions& options)
        {
            std::ostringstream stream;
            stream << "hdr_cubemap_v1|path=" << absolutePath
                   << "|resolution=" << options.cubemapResolution;
            AppendBoolOption(stream, "applyGamma", options.applyGamma);
            AppendFloatOption(stream, "exposure", options.exposure);
            AppendFloatOption(stream, "maxRadiance", options.maxRadiance);
            return stream.str();
        }

        std::string BuildIBLEnvironmentCacheKey(const std::string& absolutePath,
                                                const HDRLoadOptions& options)
        {
            std::ostringstream stream;
            stream << "ibl_environment_v2|path=" << absolutePath << "|resolution=" << options.cubemapResolution;
            AppendBoolOption(stream, "applyGamma", options.applyGamma);
            AppendFloatOption(stream, "exposure", options.exposure);
            AppendFloatOption(stream, "maxRadiance", options.maxRadiance);
            return stream.str();
        }

        std::string BuildIBLIrradianceCacheKey(const std::string& absolutePath,
                                               const HDRLoadOptions& options)
        {
            std::ostringstream stream;
            stream << "ibl_irradiance_v2|path=" << absolutePath << "|envResolution=" << options.cubemapResolution
                   << "|irradianceResolution=" << options.irradianceResolution;
            AppendBoolOption(stream, "applyGamma", options.applyGamma);
            AppendFloatOption(stream, "exposure", options.exposure);
            AppendFloatOption(stream, "maxRadiance", options.maxRadiance);
            return stream.str();
        }

        std::string BuildIBLPrefilteredCacheKey(const std::string& absolutePath,
                                                const HDRLoadOptions& options)
        {
            std::ostringstream stream;
            stream << "ibl_prefiltered_v2|path=" << absolutePath << "|envResolution=" << options.cubemapResolution
                   << "|prefilteredResolution=" << options.prefilteredResolution
                   << "|mips=" << options.prefilteredMipLevels
                   << "|samples=" << std::max(1u, options.convolutionSamples);
            AppendBoolOption(stream, "applyGamma", options.applyGamma);
            AppendFloatOption(stream, "exposure", options.exposure);
            AppendFloatOption(stream, "maxRadiance", options.maxRadiance);
            return stream.str();
        }

        std::string BuildBRDFLUTCacheKey(uint32_t resolution, uint32_t numSamples)
        {
            std::ostringstream stream;
            stream << "ibl_brdf_lut_v1|resolution=" << resolution
                   << "|samples=" << std::max(1u, numSamples);
            return stream.str();
        }

        /**
         * @brief Read the encoded source exactly once before it is decoded.
         *
         * Prepared loading hashes this returned vector and passes the same
         * vector into stb_image/tinyexr; it must never hash one disk read and
         * decode another one.
         */
        bool ReadEncodedImageBytes(const std::filesystem::path& path,
                                   std::vector<uint8>& outBytes,
                                   std::string& outError)
        {
            outBytes.clear();
            outError.clear();

            std::ifstream input(path, std::ios::binary | std::ios::ate);
            if (!input.is_open())
            {
                outError = "Cannot open HDR/EXR source: " + path.string();
                return false;
            }

            const std::streamsize byteCount = input.tellg();
            if (byteCount < 0)
            {
                outError = "Cannot determine HDR/EXR source size: " + path.string();
                return false;
            }
            input.seekg(0, std::ios::beg);

            outBytes.resize(static_cast<size_t>(byteCount));
            if (byteCount != 0 &&
                !input.read(reinterpret_cast<char*>(outBytes.data()), byteCount))
            {
                outBytes.clear();
                outError = "Cannot read HDR/EXR source bytes: " + path.string();
                return false;
            }
            return true;
        }

        ResourceContentIdentity BuildSelfContainedSourceIdentity(
            const std::vector<uint8>& sourceBytes)
        {
            ResourceContentIdentity identity;
            identity.schemaVersion = RVX_RESOURCE_CONTENT_IDENTITY_SCHEMA_VERSION;
            identity.domain = ResourceContentIdentityDomain::Source;
            identity.scope = ResourceContentIdentityScope::SelfContainedArtifact;
            identity.algorithm = ResourceContentHashAlgorithm::SHA256;
            identity.digest = Hash::FormatSHA256Digest(
                Hash::ComputeSHA256(sourceBytes.data(), sourceBytes.size()));
            identity.byteCount = static_cast<uint64>(sourceBytes.size());
            identity.fileCount = 1;
            return identity;
        }
    } // namespace

    // =========================================================================
    // Construction
    // =========================================================================

    // =========================================================================
    // IResourceLoader Interface
    // =========================================================================

    std::vector<std::string> HDRTextureLoader::GetSupportedExtensions() const
    {
        std::vector<std::string> extensions = { ".hdr" };
#if HAS_TINYEXR
        extensions.push_back(".exr");
#endif
        return extensions;
    }

    bool HDRTextureLoader::SupportsPath(
        const std::string& path) const noexcept
    {
        try
        {
            std::string extension =
                std::filesystem::path(path).extension().string();
            std::transform(
                extension.begin(), extension.end(), extension.begin(), ::tolower);
            if (extension == ".hdr") return true;
#if HAS_TINYEXR
            if (extension == ".exr") return true;
#endif
            return false;
        }
        catch (...)
        {
            return false;
        }
    }

    bool HDRTextureLoader::Supports(
        const ResourceLoaderRequest& request) const noexcept
    {
        return request.type == ResourceType::Texture &&
            request.domain == ResourceLoadDomain::Source &&
            SupportsPath(request.resolvedPath);
    }

    bool HDRTextureLoader::Prepare(const ResourceLoadPreparationContext& context,
                                   PreparedResourceBundle& outBundle,
                                   ResourceLoadError& outError)
    {
        if (context.IsCancellationRequested())
        {
            outError = {ResourceLoadErrorCode::Cancelled, "HDR load was cancelled before preparation."};
            return false;
        }

        // Capture encoded source bytes once. The identity is derived from this
        // exact immutable vector and this same vector is given to stb/tinyexr,
        // so a file replacement cannot occur between hashing and decoding.
        std::vector<uint8> sourceBytes;
        std::string readError;
        if (!ReadEncodedImageBytes(context.resolvedPath, sourceBytes, readError))
        {
            outError = {ResourceLoadErrorCode::LoaderFailure, std::move(readError)};
            return false;
        }
        const ResourceContentIdentity observedContentIdentity =
            BuildSelfContainedSourceIdentity(sourceBytes);
        if (!observedContentIdentity.IsValid())
        {
            outError = {ResourceLoadErrorCode::LoaderFailure,
                        "HDR loader could not construct an identity for consumed source bytes."};
            return false;
        }

        HDRTextureLoader preparedLoader;
        HDRLoadOptions options;
        TextureResource* texture = preparedLoader.LoadWithOptionsFromBytes(
            context.resolvedPath,
            sourceBytes,
            options);
        if (!texture)
        {
            outError = {ResourceLoadErrorCode::LoaderFailure,
                        "HDR loader failed to prepare an environment texture."};
            return false;
        }
        if (context.IsCancellationRequested())
        {
            delete texture;
            outError = {ResourceLoadErrorCode::Cancelled, "HDR load was cancelled after preparation."};
            return false;
        }

        texture->SetId(context.rootResourceId);
        texture->SetPath(context.requestedPath);
        texture->SetName(std::filesystem::path(context.requestedPath).stem().string());
        ResourceHandle<IResource> resource(texture);
        if (!outBundle.SetRoot(std::move(resource)))
        {
            outError = {ResourceLoadErrorCode::LoaderFailure,
                        "HDR loader could not construct a prepared bundle."};
            return false;
        }
        if (!outBundle.SetObservedContentIdentity(observedContentIdentity))
        {
            outError = {ResourceLoadErrorCode::LoaderFailure,
                        "HDR loader could not attach its consumed-byte identity."};
            return false;
        }
        return true;
    }

    // =========================================================================
    // Extended Loading API
    // =========================================================================

    TextureResource* HDRTextureLoader::LoadWithOptions(const std::string& path,
                                                         const HDRLoadOptions& options)
    {
        std::filesystem::path absPath = std::filesystem::absolute(path);
        std::vector<uint8> sourceBytes;
        std::string readError;
        if (!ReadEncodedImageBytes(absPath, sourceBytes, readError))
        {
            if (Log::GetCoreLogger())
            {
                RVX_CORE_WARN("HDRTextureLoader: {}", readError);
            }
            return GetDefaultEnvironmentMap();
        }

        TextureResource* texture = LoadWithOptionsFromBytes(
            absPath.string(),
            sourceBytes,
            options);
        if (!texture && Log::GetCoreLogger())
        {
            RVX_CORE_WARN("HDRTextureLoader: Failed to load: {}", absPath.string());
        }
        return texture ? texture : GetDefaultEnvironmentMap();
    }

    TextureResource* HDRTextureLoader::LoadWithOptionsFromBytes(
        const std::string& path,
        const std::vector<uint8>& sourceBytes,
        const HDRLoadOptions& options)
    {
        std::filesystem::path absPath = std::filesystem::absolute(path);
        const std::string absolutePath = absPath.string();
        const Diagnostics::TraceContext traceContext{};
        Diagnostics::TraceSpan prepareSpan = Diagnostics::BeginTraceSpan(
            traceContext,
            "CPUPrepare",
            {{"path", absolutePath}, {"assetKind", "environment"}});

        // Load HDR data
        std::vector<float> pixels;
        uint32_t width = 0;
        uint32_t height = 0;

        std::string ext = absPath.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

        bool loaded = false;
        if (ext == ".hdr")
        {
            loaded = LoadHDR(absolutePath, sourceBytes, pixels, width, height);
        }
        else if (ext == ".exr")
        {
            loaded = LoadEXR(absolutePath, sourceBytes, pixels, width, height);
        }

        if (!loaded)
        {
            prepareSpan.SetAttribute("result", "failed");
            return nullptr;
        }

        // Apply exposure
        if (options.exposure != 1.0f)
        {
            for (size_t i = 0; i < pixels.size(); ++i)
            {
                // Only apply to RGB, not alpha
                if ((i % 4) != 3)
                {
                    pixels[i] *= options.exposure;
                }
            }
        }

        LimitRadiance(pixels, options.maxRadiance);

        // Convert to cubemap if requested
        if (options.generateCubemap)
        {
            CubemapFaces cubemap = EquirectangularToCubemap(
                pixels.data(), width, height, options.cubemapResolution);

            TextureResource* texture = CreateCubemapTexture(
                cubemap,
                BuildHDRCubemapCacheKey(absolutePath, options));
            prepareSpan.SetAttribute("result", texture != nullptr ? "prepared" : "failed");
            return texture;
        }
        else
        {
            // Create equirectangular texture
            const std::string cacheKey = BuildHDREquirectCacheKey(absolutePath, options);
            ResourceId texId = GenerateHDRTextureId(cacheKey);

            auto* texture = new GeneratedHDRTextureResource();
            texture->SetId(texId);
            texture->SetPath(absolutePath);
            texture->SetName(absPath.stem().string());

            // Convert float to RGBA16F format (pack as uint16 half floats or keep as float)
            // For simplicity, we'll store as RGBA32F
            TextureMetadata metadata;
            metadata.width = width;
            metadata.height = height;
            metadata.format = TextureFormat::RGBA32F;
            metadata.mipLevels = 1;
            metadata.isSRGB = false;
            metadata.usage = TextureUsage::Color;

            // Copy float data to bytes
            std::vector<uint8_t> byteData(pixels.size() * sizeof(float));
            std::memcpy(byteData.data(), pixels.data(), byteData.size());
            const uint64 preparedBytes = static_cast<uint64>(byteData.size());

            texture->SetData(std::move(byteData), metadata);
            prepareSpan.SetAttribute("result", "prepared");
            prepareSpan.SetAttribute("bytes", preparedBytes);
            return texture;
        }
    }

    IBLData HDRTextureLoader::LoadIBL(const std::string& path,
                                       const HDRLoadOptions& options,
                                       const CancellationPredicate& cancellationRequested)
    {
        if (IsCancellationRequested(cancellationRequested))
        {
            return {};
        }

        std::filesystem::path absPath = std::filesystem::absolute(path);
        std::vector<uint8> sourceBytes;
        std::string readError;
        if (!ReadEncodedImageBytes(absPath, sourceBytes, readError))
        {
            if (Log::GetCoreLogger())
            {
                RVX_CORE_WARN("HDRTextureLoader: {}", readError);
            }
            return {};
        }

        return LoadIBLFromBytes(absPath.string(), sourceBytes, options, cancellationRequested);
    }

    IBLData HDRTextureLoader::LoadIBLFromBytes(
        const std::string& path,
        const std::vector<uint8>& sourceBytes,
        const HDRLoadOptions& options,
        const CancellationPredicate& cancellationRequested)
    {
        IBLData ibl;
        if (IsCancellationRequested(cancellationRequested))
        {
            return ibl;
        }

        std::filesystem::path absPath = std::filesystem::absolute(path);
        std::string absolutePath = absPath.string();
        const Diagnostics::TraceContext traceContext{};
        Diagnostics::TraceSpan prepareSpan = Diagnostics::BeginTraceSpan(
            traceContext,
            "CPUPrepare",
            {{"path", absolutePath}, {"assetKind", "environmentIBL"}});

        // Load HDR data
        std::vector<float> pixels;
        uint32_t width = 0;
        uint32_t height = 0;

        std::string ext = absPath.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

        bool loaded = false;
        if (ext == ".hdr")
        {
            loaded = LoadHDR(absolutePath, sourceBytes, pixels, width, height);
        }
        else if (ext == ".exr")
        {
            loaded = LoadEXR(absolutePath, sourceBytes, pixels, width, height);
        }

        if (!loaded)
        {
            prepareSpan.SetAttribute("result", "failed");
            if (Log::GetCoreLogger())
            {
                RVX_CORE_WARN("HDRTextureLoader: Failed to load for IBL: {}", absolutePath);
            }
            return ibl;
        }

        if (IsCancellationRequested(cancellationRequested))
        {
            prepareSpan.SetAttribute("result", "cancelled");
            return ibl;
        }

        if (Log::GetCoreLogger())
        {
            RVX_CORE_INFO("HDRTextureLoader: Generating IBL from {}...", absPath.filename().string());
        }

        // Apply exposure
        if (options.exposure != 1.0f)
        {
            for (size_t i = 0; i < pixels.size(); ++i)
            {
                if ((i % 4096u) == 0u && IsCancellationRequested(cancellationRequested))
                {
                    prepareSpan.SetAttribute("result", "cancelled");
                    return ibl;
                }
                if ((i % 4) != 3)
                {
                    pixels[i] *= options.exposure;
                }
            }
        }

        LimitRadiance(pixels, options.maxRadiance);

        // Generate environment cubemap
        CubemapFaces envCubemap = EquirectangularToCubemap(
            pixels.data(), width, height, options.cubemapResolution, cancellationRequested);
        const bool cancelledAfterCubemap = IsCancellationRequested(cancellationRequested);
        if (cancelledAfterCubemap || envCubemap.faceSize == 0)
        {
            prepareSpan.SetAttribute(
                "result",
                cancelledAfterCubemap ? "cancelled" : "failed");
            return ibl;
        }
        ibl.environmentMap = CreateCubemapTexture(
            envCubemap, BuildIBLEnvironmentCacheKey(absolutePath, options));
        if (!ibl.environmentMap)
        {
            prepareSpan.SetAttribute("result", "failed");
            return ibl;
        }

        // Generate irradiance map
        CubemapFaces irradianceCubemap =
            GenerateIrradianceMap(envCubemap, options.irradianceResolution, cancellationRequested);
        const bool cancelledAfterIrradiance = IsCancellationRequested(cancellationRequested);
        if (cancelledAfterIrradiance || irradianceCubemap.faceSize == 0)
        {
            DiscardIBLData(ibl);
            prepareSpan.SetAttribute(
                "result",
                cancelledAfterIrradiance ? "cancelled" : "failed");
            return ibl;
        }
        ibl.irradianceMap = CreateCubemapTexture(
            irradianceCubemap, BuildIBLIrradianceCacheKey(absolutePath, options));
        if (!ibl.irradianceMap)
        {
            DiscardIBLData(ibl);
            prepareSpan.SetAttribute("result", "failed");
            return ibl;
        }

        // Generate prefiltered map with mip chain
        std::vector<CubemapFaces> prefilteredMips = GeneratePrefilteredMap(
            envCubemap, options.prefilteredResolution, 
            options.prefilteredMipLevels, options.convolutionSamples, cancellationRequested);
        const bool cancelledAfterPrefilter = IsCancellationRequested(cancellationRequested);
        if (cancelledAfterPrefilter || prefilteredMips.empty())
        {
            DiscardIBLData(ibl);
            prepareSpan.SetAttribute(
                "result",
                cancelledAfterPrefilter ? "cancelled" : "failed");
            return ibl;
        }
        ibl.prefilteredMap = CreateCubemapTextureWithMips(
            prefilteredMips, BuildIBLPrefilteredCacheKey(absolutePath, options));
        ibl.prefilteredMipLevels = ibl.prefilteredMap
            ? ibl.prefilteredMap->GetMipLevels()
            : static_cast<uint32_t>(prefilteredMips.size());
        if (!ibl.prefilteredMap)
        {
            DiscardIBLData(ibl);
            prepareSpan.SetAttribute("result", "failed");
            return ibl;
        }

        // Generate BRDF LUT
        ibl.brdfLUT = GenerateBRDFLUT(
            options.brdfLUTResolution, options.convolutionSamples, cancellationRequested);
        if (IsCancellationRequested(cancellationRequested))
        {
            DiscardIBLData(ibl);
            prepareSpan.SetAttribute("result", "cancelled");
            return ibl;
        }
        if (!ibl.brdfLUT)
        {
            DiscardIBLData(ibl);
            prepareSpan.SetAttribute("result", "failed");
            return ibl;
        }

        if (Log::GetCoreLogger())
        {
            RVX_CORE_INFO("HDRTextureLoader: IBL generation complete for {}", absPath.filename().string());
        }

        prepareSpan.SetAttribute("result", "prepared");
        prepareSpan.SetAttribute("environmentReady", ibl.environmentMap != nullptr);
        prepareSpan.SetAttribute("irradianceReady", ibl.irradianceMap != nullptr);
        prepareSpan.SetAttribute("prefilteredReady", ibl.prefilteredMap != nullptr);
        prepareSpan.SetAttribute("brdfReady", ibl.brdfLUT != nullptr);

        ibl.observedContentIdentity = BuildSelfContainedSourceIdentity(sourceBytes);
        if (!ibl.observedContentIdentity.IsValid())
        {
            DiscardIBLData(ibl);
            prepareSpan.SetAttribute("result", "identity-failed");
        }

        return ibl;
    }

    IBLData HDRTextureLoader::LoadIBL(const std::string& path,
                                      HDRIBLQualityProfile profile,
                                      float exposure,
                                      bool applyGamma,
                                      const CancellationPredicate& cancellationRequested)
    {
        return LoadIBL(
            path,
            ResolveHDRIBLQualityProfile(profile, exposure, applyGamma),
            cancellationRequested);
    }

    TextureResource* HDRTextureLoader::GenerateBRDFLUT(
        uint32_t resolution,
        uint32_t numSamples,
        const CancellationPredicate& cancellationRequested)
    {
        if (IsCancellationRequested(cancellationRequested))
        {
            return nullptr;
        }
        const std::string cacheKey = BuildBRDFLUTCacheKey(resolution, numSamples);
        ResourceId lutId = GenerateHDRTextureId(cacheKey);

        std::vector<float> lutData(resolution * resolution * 2);  // RG16F
        const uint32_t sampleCount = std::max(1u, numSamples);

        for (uint32_t y = 0; y < resolution; ++y)
        {
            if (IsCancellationRequested(cancellationRequested))
            {
                return nullptr;
            }
            float roughness = static_cast<float>(y + 1) / static_cast<float>(resolution);

            for (uint32_t x = 0; x < resolution; ++x)
            {
                float NdotV = static_cast<float>(x + 1) / static_cast<float>(resolution);
                
                Vec3 V;
                V.x = std::sqrt(1.0f - NdotV * NdotV);
                V.y = 0.0f;
                V.z = NdotV;

                float A = 0.0f;
                float B = 0.0f;

                Vec3 N(0.0f, 0.0f, 1.0f);

                for (uint32_t i = 0; i < sampleCount; ++i)
                {
                    if ((i % 16u) == 0u && IsCancellationRequested(cancellationRequested))
                    {
                        return nullptr;
                    }
                    Vec2 xi = Hammersley(i, sampleCount);
                    Vec3 H = ImportanceSampleGGX(xi, N, roughness);
                    Vec3 L = glm::normalize(2.0f * glm::dot(V, H) * H - V);

                    float NdotL = std::max(L.z, 0.0f);
                    float NdotH = std::max(H.z, 0.0f);
                    float VdotH = std::max(glm::dot(V, H), 0.0f);

                    if (NdotL > 0.0f)
                    {
                        float G = GeometrySmithIBL(NdotV, NdotL, roughness);
                        float G_Vis = (G * VdotH) / std::max(NdotH * NdotV, 1.0e-6f);
                        float Fc = std::pow(1.0f - VdotH, 5.0f);

                        A += (1.0f - Fc) * G_Vis;
                        B += Fc * G_Vis;
                    }
                }

                A /= static_cast<float>(sampleCount);
                B /= static_cast<float>(sampleCount);

                size_t idx = (y * resolution + x) * 2;
                lutData[idx] = SanitizeFiniteNonNegative(A);
                lutData[idx + 1] = SanitizeFiniteNonNegative(B);
            }
        }

        // Create texture
        auto* texture = new GeneratedHDRTextureResource();
        texture->SetId(lutId);
        texture->SetPath(cacheKey);
        texture->SetName("BRDF_LUT");

        TextureMetadata metadata;
        metadata.width = resolution;
        metadata.height = resolution;
        metadata.format = TextureFormat::RGBA16F;  // Store as RGBA for compatibility
        metadata.mipLevels = 1;
        metadata.isSRGB = false;
        metadata.usage = TextureUsage::Data;

        // Convert to RGBA16F (pack RG into RGBA)
        std::vector<uint8_t> byteData(resolution * resolution * 4 * 2);  // 4 channels, 2 bytes each
        uint16_t* halfData = reinterpret_cast<uint16_t*>(byteData.data());

        for (uint32_t i = 0; i < resolution * resolution; ++i)
        {
            halfData[i * 4 + 0] = FloatToHalfBits(lutData[i * 2]);
            halfData[i * 4 + 1] = FloatToHalfBits(lutData[i * 2 + 1]);
            halfData[i * 4 + 2] = 0;
            halfData[i * 4 + 3] = FloatToHalfBits(1.0f);
        }

        texture->SetData(std::move(byteData), metadata);
        return texture;
    }

    // =========================================================================
    // Loading Helpers
    // =========================================================================

    bool HDRTextureLoader::LoadHDR(const std::string& path,
                                    const std::vector<uint8>& sourceBytes,
                                    std::vector<float>& outPixels,
                                    uint32_t& outWidth, uint32_t& outHeight)
    {
        const Diagnostics::TraceContext traceContext{};
        // The caller owns the only source read. Decode exactly that immutable
        // byte vector so observed content identity and parser input cannot
        // diverge due to a between-read file replacement.
        Diagnostics::TraceSpan decodeSpan = Diagnostics::BeginTraceSpan(
            traceContext,
            "TextureDecode",
            {{"path", path},
             {"decoder", "stb_image_hdr"},
             {"inMemorySource", true}});
        int width, height, channels;
        float* data = stbi_loadf_from_memory(sourceBytes.data(),
                                             static_cast<int>(sourceBytes.size()),
                                             &width,
                                             &height,
                                             &channels,
                                             4);

        if (!data)
        {
            decodeSpan.SetAttribute("result", "failed");
            if (Log::GetCoreLogger())
            {
                RVX_CORE_WARN("HDRTextureLoader: stbi_loadf failed: {}", stbi_failure_reason());
            }
            return false;
        }

        outWidth = static_cast<uint32_t>(width);
        outHeight = static_cast<uint32_t>(height);

        size_t pixelCount = static_cast<size_t>(width) * height * 4;
        outPixels.assign(data, data + pixelCount);

        stbi_image_free(data);
        decodeSpan.SetAttribute("result", "decoded");
        decodeSpan.SetAttribute("width", static_cast<uint64>(outWidth));
        decodeSpan.SetAttribute("height", static_cast<uint64>(outHeight));
        decodeSpan.SetAttribute("decodedBytes",
                                static_cast<uint64>(outPixels.size() * sizeof(float)));
        return true;
    }

    bool HDRTextureLoader::LoadEXR(const std::string& path,
                                    const std::vector<uint8>& sourceBytes,
                                    std::vector<float>& outPixels,
                                    uint32_t& outWidth, uint32_t& outHeight)
    {
        const Diagnostics::TraceContext traceContext{};
        Diagnostics::TraceSpan decodeSpan = Diagnostics::BeginTraceSpan(
            traceContext,
            "TextureDecode",
            {{"path", path},
             {"decoder", "tinyexr"},
             {"inMemorySource", true}});
#if HAS_TINYEXR
        float* data = nullptr;
        int width, height;
        const char* err = nullptr;

        // Use the memory API rather than tinyexr's file API so the parser
        // receives the exact bytes whose SHA-256 is recorded for publication.
        int ret = ::LoadEXRFromMemory(&data,
                                      &width,
                                      &height,
                                      sourceBytes.data(),
                                      sourceBytes.size(),
                                      &err);
        if (ret != TINYEXR_SUCCESS)
        {
            decodeSpan.SetAttribute("result", "failed");
            if (err)
            {
                if (Log::GetCoreLogger())
                {
                    RVX_CORE_WARN("HDRTextureLoader: tinyexr failed: {}", err);
                }
                ::FreeEXRErrorMessage(err);
            }
            return false;
        }

        outWidth = static_cast<uint32_t>(width);
        outHeight = static_cast<uint32_t>(height);

        size_t pixelCount = static_cast<size_t>(width) * height * 4;
        outPixels.assign(data, data + pixelCount);

        free(data);
        decodeSpan.SetAttribute("result", "decoded");
        decodeSpan.SetAttribute("width", static_cast<uint64>(outWidth));
        decodeSpan.SetAttribute("height", static_cast<uint64>(outHeight));
        decodeSpan.SetAttribute("decodedBytes",
                                static_cast<uint64>(outPixels.size() * sizeof(float)));
        return true;
#else
        decodeSpan.SetAttribute("result", "unsupported");
        if (Log::GetCoreLogger())
        {
            RVX_CORE_WARN("HDRTextureLoader: EXR support not compiled in (missing tinyexr)");
        }
        return false;
#endif
    }

    // =========================================================================
    // Texture Creation
    // =========================================================================

    TextureResource* HDRTextureLoader::CreateCubemapTexture(const CubemapFaces& faces,
                                                              const std::string& uniqueKey)
    {
        ResourceId texId = GenerateHDRTextureId(uniqueKey);

        auto* texture = new GeneratedHDRTextureResource();
        texture->SetId(texId);
        texture->SetPath(uniqueKey);
        
        std::filesystem::path keyPath(uniqueKey);
        texture->SetName(keyPath.stem().string());

        // Pack all faces into a single buffer
        size_t faceDataSize = faces.faceSize * faces.faceSize * 4 * sizeof(float);
        std::vector<uint8_t> cubemapData(faceDataSize * 6);

        for (int face = 0; face < 6; ++face)
        {
            std::memcpy(cubemapData.data() + face * faceDataSize,
                       faces.faces[face].data(),
                       faceDataSize);
        }

        TextureMetadata metadata;
        metadata.width = faces.faceSize;
        metadata.height = faces.faceSize;
        metadata.depth = 1;
        metadata.arrayLayers = 6;
        metadata.mipLevels = 1;
        metadata.format = TextureFormat::RGBA32F;
        metadata.isCubemap = true;
        metadata.isSRGB = false;
        metadata.usage = TextureUsage::Color;

        texture->SetData(std::move(cubemapData), metadata);
        return texture;
    }

    TextureResource* HDRTextureLoader::CreateCubemapTextureWithMips(
        const std::vector<CubemapFaces>& mipChain,
        const std::string& uniqueKey)
    {
        if (mipChain.empty())
        {
            return nullptr;
        }

        ResourceId texId = GenerateHDRTextureId(uniqueKey);

        auto* texture = new GeneratedHDRTextureResource();
        texture->SetId(texId);
        texture->SetPath(uniqueKey);

        std::filesystem::path keyPath(uniqueKey);
        texture->SetName(keyPath.stem().string());

        // Calculate total size
        size_t totalSize = 0;
        for (const auto& mip : mipChain)
        {
            totalSize += mip.faceSize * mip.faceSize * 4 * sizeof(float) * 6;
        }

        std::vector<uint8_t> cubemapData(totalSize);
        size_t offset = 0;

        for (const auto& mip : mipChain)
        {
            size_t faceDataSize = mip.faceSize * mip.faceSize * 4 * sizeof(float);
            for (int face = 0; face < 6; ++face)
            {
                std::memcpy(cubemapData.data() + offset,
                           mip.faces[face].data(),
                           faceDataSize);
                offset += faceDataSize;
            }
        }

        TextureMetadata metadata;
        metadata.width = mipChain[0].faceSize;
        metadata.height = mipChain[0].faceSize;
        metadata.depth = 1;
        metadata.arrayLayers = 6;
        metadata.mipLevels = static_cast<uint32_t>(mipChain.size());
        metadata.format = TextureFormat::RGBA32F;
        metadata.isCubemap = true;
        metadata.isSRGB = false;
        metadata.usage = TextureUsage::Color;

        texture->SetData(std::move(cubemapData), metadata);
        return texture;
    }

    // =========================================================================
    // Default Textures
    // =========================================================================

    TextureResource* HDRTextureLoader::GetDefaultEnvironmentMap()
    {
        if (!m_defaultEnvMap)
        {
            // Create a 1x1 black cubemap
            CubemapFaces faces;
            faces.faceSize = 1;
            for (int i = 0; i < 6; ++i)
            {
                faces.faces[i] = { 0.0f, 0.0f, 0.0f, 1.0f };
            }
            m_defaultEnvMap = CreateCubemapTexture(faces, "__default_env_map__");
        }
        return m_defaultEnvMap;
    }

    TextureResource* HDRTextureLoader::GetDefaultBRDFLUT()
    {
        if (!m_defaultBRDFLUT)
        {
            m_defaultBRDFLUT = GenerateBRDFLUT(64, 64);
        }
        return m_defaultBRDFLUT;
    }

    ResourceId HDRTextureLoader::GenerateHDRTextureId(const std::string& uniqueKey)
    {
        std::hash<std::string> hasher;
        return static_cast<ResourceId>(hasher(uniqueKey));
    }

} // namespace RVX::Resource
