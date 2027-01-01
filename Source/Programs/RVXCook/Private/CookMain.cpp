#include "Tools/AssetPipeline.h"
#include "Tools/Importers/ParticleEffectImporter.h"
#include "Tools/ShaderProgramCatalog.h"
#include "Tools/VirtualGeometryBuilder.h"

#include "Core/Hash/SHA256.h"
#include "Core/Log.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <exception>
#include <fstream>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
    struct Options
    {
        std::filesystem::path sourceRoot;
        std::filesystem::path outputRoot;
        std::filesystem::path manifestPath;
        std::filesystem::path profilePath;
        std::filesystem::path shaderCatalogPath;
        RVX::RHIBackendType shaderBackend = RVX::RHIBackendType::None;
        RVX::Tools::TextureImportOptions textureOptions;
        bool hasTextureOptions = false;
        bool recursive = true;
        bool failOnErrors = false;
        bool rewriteGltfTextureUris = false;
        bool modelOnly = false;
        bool showHelp = false;
    };

    struct TextureCompressionRule
    {
        std::string pattern;
        RVX::Tools::TextureCompressionMode mode = RVX::Tools::TextureCompressionMode::Auto;
    };

    struct CookProfile
    {
        bool hasDefaultTextureCompression = false;
        RVX::Tools::TextureCompressionMode defaultTextureCompression = RVX::Tools::TextureCompressionMode::Auto;
        std::vector<TextureCompressionRule> textureCompressionRules;
        bool hasMeshOptions = false;
        RVX::Tools::MeshImportOptions meshOptions;
        bool hasModelOptions = false;
        bool hasToonMaterialParameters = false;
        RVX::Tools::ModelImportOptions modelOptions;
        bool hasEnvironmentQuality = false;
        RVX::Tools::EnvironmentImportOptions environmentOptions;
        bool HasEnvironmentOptions() const
        {
            return hasEnvironmentQuality || environmentOptions.localIrradiance.has_value();
        }
        std::unordered_map<std::string, std::unordered_set<std::string>> materialFields;
        std::unordered_map<std::string, uint32_t> requiredTransportFlags;
    };

    std::string ToLower(std::string value)
    {
        std::transform(value.begin(),
                       value.end(),
                       value.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        return value;
    }

    std::string Trim(std::string value)
    {
        auto isSpace = [](unsigned char ch) { return std::isspace(ch) != 0; };
        value.erase(value.begin(), std::find_if(value.begin(), value.end(), [&](char ch)
        {
            return !isSpace(static_cast<unsigned char>(ch));
        }));
        value.erase(std::find_if(value.rbegin(), value.rend(), [&](char ch)
        {
            return !isSpace(static_cast<unsigned char>(ch));
        }).base(), value.end());
        return value;
    }

    std::string NormalizeProfilePath(std::string value)
    {
        std::replace(value.begin(), value.end(), '\\', '/');
        return ToLower(value);
    }

    bool WildcardMatch(const std::string& pattern, const std::string& value)
    {
        size_t patternIndex = 0;
        size_t valueIndex = 0;
        size_t starIndex = std::string::npos;
        size_t retryValueIndex = 0;

        while (valueIndex < value.size())
        {
            if (patternIndex < pattern.size() &&
                (pattern[patternIndex] == '?' || pattern[patternIndex] == value[valueIndex]))
            {
                ++patternIndex;
                ++valueIndex;
            }
            else if (patternIndex < pattern.size() && pattern[patternIndex] == '*')
            {
                starIndex = patternIndex++;
                retryValueIndex = valueIndex;
            }
            else if (starIndex != std::string::npos)
            {
                patternIndex = starIndex + 1;
                valueIndex = ++retryValueIndex;
            }
            else
            {
                return false;
            }
        }

        while (patternIndex < pattern.size() && pattern[patternIndex] == '*')
        {
            ++patternIndex;
        }

        return patternIndex == pattern.size();
    }

    void SetTextureCompressionMode(RVX::Tools::TextureImportOptions& options,
                                   RVX::Tools::TextureCompressionMode mode)
    {
        options.compressionMode = mode;
        options.compress = mode != RVX::Tools::TextureCompressionMode::None;
    }

    bool ParseTextureCompressionMode(const std::string& value,
                                     RVX::Tools::TextureCompressionMode& outMode)
    {
        const std::string mode = ToLower(value);
        if (mode == "auto")
        {
            outMode = RVX::Tools::TextureCompressionMode::Auto;
            return true;
        }
        if (mode == "none" || mode == "off" || mode == "uncompressed")
        {
            outMode = RVX::Tools::TextureCompressionMode::None;
            return true;
        }
        if (mode == "bc1")
        {
            outMode = RVX::Tools::TextureCompressionMode::BC1;
            return true;
        }
        if (mode == "bc3")
        {
            outMode = RVX::Tools::TextureCompressionMode::BC3;
            return true;
        }
        if (mode == "bc5")
        {
            outMode = RVX::Tools::TextureCompressionMode::BC5;
            return true;
        }
        if (mode == "bc7")
        {
            outMode = RVX::Tools::TextureCompressionMode::BC7;
            return true;
        }

        return false;
    }

    bool ParseMaterialShadingModel(const std::string& value,
                                   RVX::MaterialShadingModel& outModel)
    {
        const std::string normalized = ToLower(value);
        if (normalized == "standard-lit" || normalized == "standardlit")
        {
            outModel = RVX::MaterialShadingModel::StandardLit;
            return true;
        }
        if (normalized == "toon-lit" || normalized == "toonlit")
        {
            outModel = RVX::MaterialShadingModel::ToonLit;
            return true;
        }
        if (normalized == "unlit")
        {
            outModel = RVX::MaterialShadingModel::Unlit;
            return true;
        }
        if (normalized == "thin-transmission" || normalized == "thintransmission")
        {
            outModel = RVX::MaterialShadingModel::ThinTransmission;
            return true;
        }
        return false;
    }

    bool ParseMaterialBlendMode(const std::string& value,
                                RVX::MaterialBlendMode& outMode)
    {
        const std::string normalized = ToLower(value);
        if (normalized == "opaque")
        {
            outMode = RVX::MaterialBlendMode::Opaque;
            return true;
        }
        if (normalized == "masked")
        {
            outMode = RVX::MaterialBlendMode::Masked;
            return true;
        }
        if (normalized == "alpha-blend" || normalized == "alphablend")
        {
            outMode = RVX::MaterialBlendMode::AlphaBlend;
            return true;
        }
        if (normalized == "premultiplied")
        {
            outMode = RVX::MaterialBlendMode::Premultiplied;
            return true;
        }
        if (normalized == "additive")
        {
            outMode = RVX::MaterialBlendMode::Additive;
            return true;
        }
        return false;
    }

    bool ParseMaterialTranslucencyPhase(
        const std::string& value,
        RVX::MaterialTranslucencyPhase& outPhase)
    {
        const std::string normalized = ToLower(value);
        if (normalized == "opaque")
        {
            outPhase = RVX::MaterialTranslucencyPhase::Opaque;
            return true;
        }
        if (normalized == "standard")
        {
            outPhase = RVX::MaterialTranslucencyPhase::Standard;
            return true;
        }
        if (normalized == "after-tone-map" || normalized == "aftertonemap")
        {
            outPhase = RVX::MaterialTranslucencyPhase::AfterToneMap;
            return true;
        }
        return false;
    }

    bool ParseMaterialCullMode(const std::string& value,
                               RVX::MaterialCullMode& outMode)
    {
        const std::string normalized = ToLower(value);
        if (normalized == "back")
        {
            outMode = RVX::MaterialCullMode::Back;
            return true;
        }
        if (normalized == "no-cull" || normalized == "nocull")
        {
            outMode = RVX::MaterialCullMode::NoCull;
            return true;
        }
        return false;
    }

    bool ParseMaterialShadowPolicy(const std::string& value,
                                   RVX::MaterialShadowPolicy& outPolicy)
    {
        const std::string normalized = ToLower(value);
        if (normalized == "none")
        {
            outPolicy = RVX::MaterialShadowPolicy::None;
            return true;
        }
        if (normalized == "cast")
        {
            outPolicy = RVX::MaterialShadowPolicy::Cast;
            return true;
        }
        if (normalized == "receive")
        {
            outPolicy = RVX::MaterialShadowPolicy::Receive;
            return true;
        }
        if (normalized == "cast-and-receive" || normalized == "castandreceive")
        {
            outPolicy = RVX::MaterialShadowPolicy::CastAndReceive;
            return true;
        }
        return false;
    }

    bool ParseShaderBackend(const std::string& value,
                            RVX::RHIBackendType& outBackend)
    {
        const std::string backend = ToLower(value);
        if (backend == "dx11")
        {
            outBackend = RVX::RHIBackendType::DX11;
            return true;
        }
        if (backend == "dx12")
        {
            outBackend = RVX::RHIBackendType::DX12;
            return true;
        }
        if (backend == "vulkan")
        {
            outBackend = RVX::RHIBackendType::Vulkan;
            return true;
        }
        if (backend == "metal")
        {
            outBackend = RVX::RHIBackendType::Metal;
            return true;
        }
        if (backend == "opengl")
        {
            outBackend = RVX::RHIBackendType::OpenGL;
            return true;
        }
        return false;
    }

    bool ParseBoolValue(const std::string& value, bool& outValue)
    {
        const std::string normalized = ToLower(value);
        if (normalized == "1" || normalized == "true" || normalized == "yes" || normalized == "on")
        {
            outValue = true;
            return true;
        }
        if (normalized == "0" || normalized == "false" || normalized == "no" || normalized == "off")
        {
            outValue = false;
            return true;
        }
        return false;
    }

    bool ParseIntValue(const std::string& value, int& outValue)
    {
        try
        {
            size_t parsed = 0;
            const int result = std::stoi(value, &parsed, 10);
            if (parsed != value.size())
            {
                return false;
            }
            outValue = result;
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    bool ParseFloatValue(const std::string& value, float& outValue)
    {
        try
        {
            size_t parsed = 0;
            const float result = std::stof(value, &parsed);
            if (parsed != value.size())
            {
                return false;
            }
            outValue = result;
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    bool ParseTransportField(const std::string& field, const std::string& value,
                             RVX::MaterialTransportParameters& p, uint32_t& requiredFlags)
    {
        using namespace RVX;
        if (field == "transport")
        {
            const auto mode = ToLower(value);
            if (mode == "anisotropy") p.flags = RVX_MATERIAL_TRANSPORT_ANISOTROPY;
            else if (mode == "sheen") p.flags = RVX_MATERIAL_TRANSPORT_SHEEN;
            else if (mode == "anisotropy+sheen" || mode == "sheen+anisotropy")
                p.flags = RVX_MATERIAL_TRANSPORT_ANISOTROPY | RVX_MATERIAL_TRANSPORT_SHEEN;
            else if (mode == "leaf") p.flags = RVX_MATERIAL_TRANSPORT_LEAF;
            else if (mode == "solid") p.flags = RVX_MATERIAL_TRANSPORT_SOLID;
            else if (mode == "subsurface") p.flags = RVX_MATERIAL_TRANSPORT_SUBSURFACE;
            else if (mode == "fiber") p.flags = RVX_MATERIAL_TRANSPORT_FIBER;
            else return false;
            return true;
        }

        const std::string_view name = std::string_view(field).substr(sizeof("transport.") - 1);
        float parsed = 0.0f;
        if (!ParseFloatValue(value, parsed) || !std::isfinite(parsed))
            return false;
        const auto set = [&](float& component, uint32_t flag)
        {
            component = parsed;
            requiredFlags |= flag;
            return true;
        };
        const auto rgb = [&](const char* prefix, Vec3& vector, uint32_t flag)
        {
            if (!name.starts_with(prefix))
                return false;
            const auto channel = name.substr(std::string_view(prefix).size());
            if (channel == "red") return set(vector.x, flag);
            if (channel == "green") return set(vector.y, flag);
            if (channel == "blue") return set(vector.z, flag);
            return false;
        };
        if (name == "anisotropystrength") return set(p.anisotropyStrength, RVX_MATERIAL_TRANSPORT_ANISOTROPY);
        if (name == "anisotropyrotation") return set(p.anisotropyRotation, RVX_MATERIAL_TRANSPORT_ANISOTROPY);
        if (name == "sheenroughness") return set(p.sheenRoughness, RVX_MATERIAL_TRANSPORT_SHEEN);
        if (name == "leafweight") return set(p.leafWeight, RVX_MATERIAL_TRANSPORT_LEAF);
        if (name == "subsurfaceweight") return set(p.subsurfaceWeight, RVX_MATERIAL_TRANSPORT_SUBSURFACE);
        if (name == "longitudinalroughness") return set(p.longitudinalRoughness, RVX_MATERIAL_TRANSPORT_FIBER);
        if (name == "azimuthalroughness") return set(p.azimuthalRoughness, RVX_MATERIAL_TRANSPORT_FIBER);
        return rgb("sheencolor.", p.sheenColor, RVX_MATERIAL_TRANSPORT_SHEEN) ||
               rgb("leafcolor.", p.leafColor, RVX_MATERIAL_TRANSPORT_LEAF) ||
               rgb("meanfreepathmeters.", p.meanFreePathMeters, RVX_MATERIAL_TRANSPORT_SUBSURFACE) ||
               rgb("fiberabsorption.", p.fiberAbsorption, RVX_MATERIAL_TRANSPORT_FIBER);
    }

    bool LoadCookProfile(const std::filesystem::path& profilePath,
                         CookProfile& profile,
                         std::string& outError)
    {
        std::ifstream file(profilePath);
        if (!file.is_open())
        {
            outError = "Failed to open cook profile: " + profilePath.string();
            return false;
        }

        bool sawHeader = false;
        std::string line;
        size_t lineNumber = 0;
        while (std::getline(file, line))
        {
            ++lineNumber;
            line = Trim(line);
            if (line.empty() || line[0] == '#' || line[0] == ';')
            {
                continue;
            }

            if (!sawHeader)
            {
                if (line != "RVX_COOK_PROFILE_V1")
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " must be RVX_COOK_PROFILE_V1";
                    return false;
                }
                sawHeader = true;
                continue;
            }

            const size_t separator = line.find('=');
            if (separator == std::string::npos)
            {
                outError = "Cook profile line " + std::to_string(lineNumber) +
                           " is missing '='";
                return false;
            }

            const std::string key = Trim(line.substr(0, separator));
            const std::string value = Trim(line.substr(separator + 1));
            const std::string keyLower = ToLower(key);

            if (keyLower == "environment.localirradiance")
            {
                if (profile.environmentOptions.localIrradiance)
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " duplicates environment.localIrradiance";
                    return false;
                }
                if (value.empty())
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " requires a nonempty environment.localIrradiance path";
                    return false;
                }
                profile.environmentOptions.localIrradiance = value;
                continue;
            }
            if (keyLower == "environment.quality")
            {
                if (profile.hasEnvironmentQuality)
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " duplicates environment.quality";
                    return false;
                }
                const std::string quality = ToLower(value);
                if (quality == "validation") profile.environmentOptions.quality = 0;
                else if (quality == "low") profile.environmentOptions.quality = 1;
                else if (quality == "default") profile.environmentOptions.quality = 2;
                else if (quality == "high") profile.environmentOptions.quality = 3;
                else
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " has unsupported environment.quality value: " + value +
                               " (expected validation, low, default, or high)";
                    return false;
                }
                profile.hasEnvironmentQuality = true;
                continue;
            }

            if (keyLower == "texture.compression" || keyLower == "texture.compression.default")
            {
                RVX::Tools::TextureCompressionMode mode = RVX::Tools::TextureCompressionMode::Auto;
                if (!ParseTextureCompressionMode(value, mode))
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " has unsupported texture compression mode: " + value;
                    return false;
                }

                profile.defaultTextureCompression = mode;
                profile.hasDefaultTextureCompression = true;
                continue;
            }

            constexpr const char* prefix = "texture.compression[";
            constexpr const char* suffix = "]";
            if (keyLower.rfind(prefix, 0) == 0 &&
                keyLower.size() > std::char_traits<char>::length(prefix) + std::char_traits<char>::length(suffix) &&
                keyLower.back() == ']')
            {
                RVX::Tools::TextureCompressionMode mode = RVX::Tools::TextureCompressionMode::Auto;
                if (!ParseTextureCompressionMode(value, mode))
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " has unsupported texture compression mode: " + value;
                    return false;
                }

                const size_t patternBegin = std::char_traits<char>::length(prefix);
                const size_t patternLength = key.size() - patternBegin - std::char_traits<char>::length(suffix);
                std::string pattern = NormalizeProfilePath(Trim(key.substr(patternBegin, patternLength)));
                if (pattern.empty())
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " has an empty texture compression pattern";
                    return false;
                }

                profile.textureCompressionRules.push_back({std::move(pattern), mode});
                continue;
            }

            if (keyLower == "mesh.generatetangents")
            {
                bool parsed = false;
                if (!ParseBoolValue(value, parsed))
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " has unsupported mesh.generateTangents value: " + value;
                    return false;
                }
                profile.meshOptions.generateTangents = parsed;
                profile.hasMeshOptions = true;
                continue;
            }

            if (keyLower == "mesh.optimizemesh")
            {
                bool parsed = false;
                if (!ParseBoolValue(value, parsed))
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " has unsupported mesh.optimizeMesh value: " + value;
                    return false;
                }
                profile.meshOptions.optimizeMesh = parsed;
                profile.hasMeshOptions = true;
                continue;
            }

            if (keyLower == "mesh.generatelods")
            {
                bool parsed = false;
                if (!ParseBoolValue(value, parsed))
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " has unsupported mesh.generateLODs value: " + value;
                    return false;
                }
                profile.meshOptions.generateLODs = parsed;
                profile.hasMeshOptions = true;
                continue;
            }

            if (keyLower == "mesh.lodcount")
            {
                int parsed = 0;
                if (!ParseIntValue(value, parsed) || parsed < 1 || parsed > 16)
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " has unsupported mesh.lodCount value: " + value;
                    return false;
                }
                profile.meshOptions.lodCount = parsed;
                profile.hasMeshOptions = true;
                continue;
            }

            if (keyLower == "mesh.lodreductionfactor")
            {
                float parsed = 0.0f;
                if (!ParseFloatValue(value, parsed) || !std::isfinite(parsed) ||
                    parsed <= 0.0f || parsed >= 1.0f)
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " has unsupported mesh.lodReductionFactor value: " + value;
                    return false;
                }
                profile.meshOptions.lodReductionFactor = parsed;
                profile.hasMeshOptions = true;
                continue;
            }

            if (keyLower == "model.material.shadingmodel")
            {
                const std::string shadingModel = ToLower(value);
                if (shadingModel == "source")
                {
                    profile.modelOptions.overrideAllMaterialsToToonLit = false;
                }
                else if (shadingModel == "toon-lit" || shadingModel == "toonlit")
                {
                    profile.modelOptions.overrideAllMaterialsToToonLit = true;
                }
                else
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " has unsupported model.material.shadingModel value: " + value;
                    return false;
                }
                profile.hasModelOptions = true;
                continue;
            }

            const auto parseToonFloat = [&](float& destination,
                                            const char* settingName) -> bool
            {
                float parsed = 0.0f;
                if (!ParseFloatValue(value, parsed) || !std::isfinite(parsed))
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " has unsupported " + settingName + " value: " + value;
                    return false;
                }
                destination = parsed;
                profile.hasModelOptions = true;
                profile.hasToonMaterialParameters = true;
                return true;
            };
            if (keyLower == "model.material.toonbands")
            {
                if (!parseToonFloat(profile.modelOptions.toonBands,
                                    "model.material.toonBands")) return false;
                continue;
            }
            if (keyLower == "model.material.toonspecularthreshold")
            {
                if (!parseToonFloat(profile.modelOptions.toonSpecularThreshold,
                                    "model.material.toonSpecularThreshold")) return false;
                continue;
            }
            if (keyLower == "model.material.toonrimstrength")
            {
                if (!parseToonFloat(profile.modelOptions.toonRimStrength,
                                    "model.material.toonRimStrength")) return false;
                continue;
            }
            if (keyLower == "model.material.toonoutlinewidth")
            {
                if (!parseToonFloat(profile.modelOptions.toonOutlineWidth,
                                    "model.material.toonOutlineWidth")) return false;
                continue;
            }
            if (keyLower == "model.material.toonshadowtint.red")
            {
                if (!parseToonFloat(profile.modelOptions.toonShadowTintRed,
                                    "model.material.toonShadowTint.red")) return false;
                continue;
            }
            if (keyLower == "model.material.toonshadowtint.green")
            {
                if (!parseToonFloat(profile.modelOptions.toonShadowTintGreen,
                                    "model.material.toonShadowTint.green")) return false;
                continue;
            }
            if (keyLower == "model.material.toonshadowtint.blue")
            {
                if (!parseToonFloat(profile.modelOptions.toonShadowTintBlue,
                                    "model.material.toonShadowTint.blue")) return false;
                continue;
            }

            constexpr std::string_view materialOverridePrefix = "model.material.";
            if (keyLower.size() >= materialOverridePrefix.size() &&
                keyLower.compare(0,
                                 materialOverridePrefix.size(),
                                 materialOverridePrefix.data(),
                                 materialOverridePrefix.size()) == 0)
            {
                const std::string remainder = key.substr(materialOverridePrefix.size());
                const size_t fieldSeparator = remainder.find('.');
                if (fieldSeparator == std::string::npos || fieldSeparator == 0 ||
                    fieldSeparator + 1 >= remainder.size())
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " must use model.material.<ExactMaterialName>.<field>";
                    return false;
                }

                const std::string materialName = remainder.substr(0, fieldSeparator);
                const std::string field = ToLower(remainder.substr(fieldSeparator + 1));
                if (materialName.find_first_of("\r\n") != std::string::npos ||
                    materialName.find('\0') != std::string::npos)
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " has an invalid exact material name";
                    return false;
                }

                RVX::Tools::MaterialCookOverride* materialOverride = nullptr;
                for (RVX::Tools::MaterialCookOverride& candidate :
                     profile.modelOptions.materialOverrides)
                {
                    if (candidate.materialName == materialName)
                    {
                        materialOverride = &candidate;
                        break;
                    }
                }
                if (!materialOverride)
                {
                    profile.modelOptions.materialOverrides.push_back({});
                    materialOverride =
                        &profile.modelOptions.materialOverrides.back();
                    materialOverride->materialName = materialName;
                }

                if (!profile.materialFields[materialName].insert(field).second)
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " repeats field '" + field + "' for exact material '" +
                               materialName + "'";
                    return false;
                }
                if (field == "transport" || field.starts_with("transport."))
                {
                    if (!ParseTransportField(field, value, materialOverride->transport,
                                             profile.requiredTransportFlags[materialName]))
                    {
                        outError = "Cook profile line " + std::to_string(lineNumber) +
                                   " has an invalid transport field or value: " + key + "=" + value;
                        return false;
                    }
                    profile.hasModelOptions = true;
                    continue;
                }

                const auto parseFloat = [&](std::optional<float>& destination,
                                            const char* name,
                                            float minimum,
                                            float maximum) -> bool
                {
                    float parsed = 0.0f;
                    if (!ParseFloatValue(value, parsed) || !std::isfinite(parsed) ||
                        parsed < minimum || parsed > maximum)
                    {
                        outError = "Cook profile line " + std::to_string(lineNumber) +
                                   " has unsupported " + name + " value: " + value;
                        return false;
                    }
                    destination = parsed;
                    return true;
                };

                if (field == "shadingmodel")
                {
                    RVX::MaterialShadingModel parsed{};
                    if (!ParseMaterialShadingModel(value, parsed))
                    {
                        outError = "Cook profile line " + std::to_string(lineNumber) +
                                   " has unsupported shadingModel value: " + value;
                        return false;
                    }
                    materialOverride->shadingModel = parsed;
                }
                else if (field == "blendmode")
                {
                    RVX::MaterialBlendMode parsed{};
                    if (!ParseMaterialBlendMode(value, parsed))
                    {
                        outError = "Cook profile line " + std::to_string(lineNumber) +
                                   " has unsupported blendMode value: " + value;
                        return false;
                    }
                    materialOverride->blendMode = parsed;
                }
                else if (field == "translucencyphase")
                {
                    RVX::MaterialTranslucencyPhase parsed{};
                    if (!ParseMaterialTranslucencyPhase(value, parsed))
                    {
                        outError = "Cook profile line " + std::to_string(lineNumber) +
                                   " has unsupported translucencyPhase value: " + value;
                        return false;
                    }
                    materialOverride->translucencyPhase = parsed;
                }
                else if (field == "cullmode")
                {
                    RVX::MaterialCullMode parsed{};
                    if (!ParseMaterialCullMode(value, parsed))
                    {
                        outError = "Cook profile line " + std::to_string(lineNumber) +
                                   " has unsupported cullMode value: " + value;
                        return false;
                    }
                    materialOverride->cullMode = parsed;
                }
                else if (field == "shadowpolicy")
                {
                    RVX::MaterialShadowPolicy parsed{};
                    if (!ParseMaterialShadowPolicy(value, parsed))
                    {
                        outError = "Cook profile line " + std::to_string(lineNumber) +
                                   " has unsupported shadowPolicy value: " + value;
                        return false;
                    }
                    materialOverride->shadowPolicy = parsed;
                }
                else if (field == "sortpriority")
                {
                    int parsed = 0;
                    if (!ParseIntValue(value, parsed))
                    {
                        outError = "Cook profile line " + std::to_string(lineNumber) +
                                   " has unsupported sortPriority value: " + value;
                        return false;
                    }
                    materialOverride->sortPriority = static_cast<int32_t>(parsed);
                }
                else if (field == "transmission")
                {
                    if (!parseFloat(materialOverride->transmission, "transmission", 0.0f, 1.0f))
                        return false;
                }
                else if (field == "indexofrefraction")
                {
                    if (!parseFloat(materialOverride->indexOfRefraction, "indexOfRefraction", 1.0f, 3.0f))
                        return false;
                }
                else if (field == "thickness")
                {
                    if (!parseFloat(materialOverride->thickness, "thickness", 0.0f, 100000.0f))
                        return false;
                }
                else if (field == "attenuationcolor.red")
                {
                    if (!parseFloat(materialOverride->attenuationColorRed, "attenuationColor.red", 0.0f, 1.0f))
                        return false;
                }
                else if (field == "attenuationcolor.green")
                {
                    if (!parseFloat(materialOverride->attenuationColorGreen, "attenuationColor.green", 0.0f, 1.0f))
                        return false;
                }
                else if (field == "attenuationcolor.blue")
                {
                    if (!parseFloat(materialOverride->attenuationColorBlue, "attenuationColor.blue", 0.0f, 1.0f))
                        return false;
                }
                else if (field == "attenuationdistance")
                {
                    if (!parseFloat(materialOverride->attenuationDistance, "attenuationDistance", 0.0f, 1000000.0f))
                        return false;
                }
                else if (field == "emissivestrength")
                {
                    if (!parseFloat(materialOverride->emissiveStrength, "emissiveStrength", 0.0f, 65504.0f))
                        return false;
                }
                else
                {
                    outError = "Cook profile line " + std::to_string(lineNumber) +
                               " has unsupported exact material field: " + field;
                    return false;
                }

                profile.hasModelOptions = true;
                continue;
            }

            outError = "Cook profile line " + std::to_string(lineNumber) +
                       " has unsupported key: " + key;
            return false;
        }

        if (!sawHeader)
        {
            outError = "Cook profile is empty or missing RVX_COOK_PROFILE_V1: " + profilePath.string();
            return false;
        }
        if (profile.hasToonMaterialParameters &&
            !profile.modelOptions.overrideAllMaterialsToToonLit)
        {
            outError = "Cook profile ToonLit parameters require model.material.shadingModel=toon-lit";
            return false;
        }
        for (const auto& item : profile.modelOptions.materialOverrides)
        {
            const auto required = profile.requiredTransportFlags.find(item.materialName);
            if (required == profile.requiredTransportFlags.end())
                continue;
            if (item.transport.flags == 0 || (required->second & ~item.transport.flags) != 0)
            {
                outError = "Cook profile transport parameters require a matching explicit "
                           "model.material." + item.materialName + ".transport mode";
                return false;
            }
            // Solid transmission can inherit its thickness and transmission
            // from glTF. The finalizer checks those after source resolution.
            RVX::MaterialSourceData source;
            source.transport = item.transport;
            if (source.transport.flags != RVX::RVX_MATERIAL_TRANSPORT_SOLID &&
                !RVX::ValidateMaterialSourceData(source, outError))
            {
                outError = "Cook profile material '" + item.materialName + "': " + outError;
                return false;
            }
        }

        outError.clear();
        return true;
    }

    std::optional<RVX::Tools::TextureCompressionMode> MatchTextureCompressionRule(
        const CookProfile& profile,
        const std::filesystem::path& sourceRoot,
        const std::filesystem::path& sourcePath)
    {
        std::error_code ec;
        std::filesystem::path relativePath = std::filesystem::relative(sourcePath, sourceRoot, ec);
        const std::string normalizedPath = NormalizeProfilePath(
            ec ? sourcePath.generic_string() : relativePath.generic_string());

        std::optional<RVX::Tools::TextureCompressionMode> result;
        for (const TextureCompressionRule& rule : profile.textureCompressionRules)
        {
            if (WildcardMatch(rule.pattern, normalizedPath))
            {
                result = rule.mode;
            }
        }

        return result;
    }

    uint64_t GetFileWriteTimeTicks(const std::filesystem::path& path)
    {
        std::error_code ec;
        const auto time = std::filesystem::last_write_time(path, ec);
        if (ec)
        {
            return 0;
        }
        return static_cast<uint64_t>(time.time_since_epoch().count());
    }

    uint64_t GetFileSizeBytes(const std::filesystem::path& path)
    {
        std::error_code ec;
        const uintmax_t size = std::filesystem::file_size(path, ec);
        if (ec)
        {
            return 0;
        }
        return static_cast<uint64_t>(size);
    }

    std::string ToGenericPathString(const std::filesystem::path& path)
    {
        return path.generic_string();
    }

    bool IsGltfSourceFile(const std::filesystem::path& path)
    {
        return ToLower(path.extension().string()) == ".gltf";
    }

    bool HasUriScheme(const std::string& uri)
    {
        const size_t colon = uri.find(':');
        if (colon == std::string::npos || colon == 0)
        {
            return false;
        }

        const size_t slash = uri.find_first_of("/\\");
        if (slash != std::string::npos && slash < colon)
        {
            return false;
        }

        for (size_t i = 0; i < colon; ++i)
        {
            const unsigned char ch = static_cast<unsigned char>(uri[i]);
            if (!(std::isalnum(ch) || ch == '+' || ch == '-' || ch == '.'))
            {
                return false;
            }
        }

        return true;
    }

    bool IsCookedTextureArtifactUri(const std::string& uri)
    {
        return ToLower(std::filesystem::path(uri).extension().string()) == ".rva";
    }

    bool IsJsonWhitespace(char ch)
    {
        return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
    }

    size_t SkipJsonWhitespace(const std::string& text, size_t offset)
    {
        while (offset < text.size() && IsJsonWhitespace(text[offset]))
        {
            ++offset;
        }
        return offset;
    }

    std::optional<std::string> DecodeJsonString(const std::string& text,
                                                size_t quoteOffset,
                                                size_t& outEndQuote)
    {
        if (quoteOffset >= text.size() || text[quoteOffset] != '"')
        {
            return std::nullopt;
        }

        std::string decoded;
        for (size_t i = quoteOffset + 1; i < text.size(); ++i)
        {
            const char ch = text[i];
            if (ch == '"')
            {
                outEndQuote = i;
                return decoded;
            }

            if (ch != '\\')
            {
                decoded.push_back(ch);
                continue;
            }

            if (i + 1 >= text.size())
            {
                return std::nullopt;
            }

            const char escaped = text[++i];
            switch (escaped)
            {
                case '"': decoded.push_back('"'); break;
                case '\\': decoded.push_back('\\'); break;
                case '/': decoded.push_back('/'); break;
                case 'b': decoded.push_back('\b'); break;
                case 'f': decoded.push_back('\f'); break;
                case 'n': decoded.push_back('\n'); break;
                case 'r': decoded.push_back('\r'); break;
                case 't': decoded.push_back('\t'); break;
                case 'u':
                    if (i + 4 >= text.size())
                    {
                        return std::nullopt;
                    }
                    decoded.push_back('?');
                    i += 4;
                    break;
                default:
                    return std::nullopt;
            }
        }

        return std::nullopt;
    }

    std::string EncodeJsonString(const std::string& value)
    {
        std::string encoded;
        encoded.reserve(value.size() + 2);
        encoded.push_back('"');
        for (char ch : value)
        {
            switch (ch)
            {
                case '"': encoded += "\\\""; break;
                case '\\': encoded += "\\\\"; break;
                case '\b': encoded += "\\b"; break;
                case '\f': encoded += "\\f"; break;
                case '\n': encoded += "\\n"; break;
                case '\r': encoded += "\\r"; break;
                case '\t': encoded += "\\t"; break;
                default: encoded.push_back(ch); break;
            }
        }
        encoded.push_back('"');
        return encoded;
    }

    bool FindMatchingJsonArrayEnd(const std::string& text, size_t arrayStart, size_t& outArrayEnd)
    {
        if (arrayStart >= text.size() || text[arrayStart] != '[')
        {
            return false;
        }

        size_t depth = 0;
        for (size_t i = arrayStart; i < text.size(); ++i)
        {
            if (text[i] == '"')
            {
                size_t endQuote = 0;
                if (!DecodeJsonString(text, i, endQuote))
                {
                    return false;
                }
                i = endQuote;
                continue;
            }

            if (text[i] == '[')
            {
                ++depth;
            }
            else if (text[i] == ']')
            {
                if (depth == 0)
                {
                    return false;
                }
                --depth;
                if (depth == 0)
                {
                    outArrayEnd = i;
                    return true;
                }
            }
        }

        return false;
    }

    bool FindJsonArrayProperty(const std::string& text,
                               const char* propertyName,
                               size_t& outArrayStart,
                               size_t& outArrayEnd)
    {
        for (size_t i = 0; i < text.size(); ++i)
        {
            if (text[i] != '"')
            {
                continue;
            }

            size_t endQuote = 0;
            std::optional<std::string> property = DecodeJsonString(text, i, endQuote);
            if (!property)
            {
                return false;
            }

            i = endQuote;
            if (*property != propertyName)
            {
                continue;
            }

            size_t valueOffset = SkipJsonWhitespace(text, endQuote + 1);
            if (valueOffset >= text.size() || text[valueOffset] != ':')
            {
                continue;
            }

            valueOffset = SkipJsonWhitespace(text, valueOffset + 1);
            if (valueOffset >= text.size() || text[valueOffset] != '[')
            {
                continue;
            }

            outArrayStart = valueOffset;
            return FindMatchingJsonArrayEnd(text, outArrayStart, outArrayEnd);
        }

        return false;
    }

    std::optional<std::string> ResolveCookedTextureUri(
        const std::string& uri,
        const std::filesystem::path& sourceRoot,
        const std::filesystem::path& outputRoot,
        const std::filesystem::path& sourceGltfPath,
        const std::filesystem::path& outputGltfPath,
        const std::unordered_map<std::string, std::string>& textureOutputBySource)
    {
        const std::string lowerUri = ToLower(uri);
        if (lowerUri.rfind("data:", 0) == 0 ||
            HasUriScheme(uri) ||
            IsCookedTextureArtifactUri(uri))
        {
            return std::nullopt;
        }

        std::filesystem::path textureSourcePath = sourceGltfPath.parent_path() / std::filesystem::path(uri);
        textureSourcePath = textureSourcePath.lexically_normal();

        std::error_code ec;
        const std::filesystem::path relativeSourcePath =
            std::filesystem::relative(textureSourcePath, sourceRoot, ec);
        if (ec)
        {
            return std::nullopt;
        }

        const std::string sourceKey = NormalizeProfilePath(relativeSourcePath.generic_string());
        auto it = textureOutputBySource.find(sourceKey);
        if (it == textureOutputBySource.end())
        {
            return std::nullopt;
        }

        const std::filesystem::path cookedTexturePath =
            (outputRoot / std::filesystem::path(it->second)).lexically_normal();
        std::filesystem::path relativeCookedUri =
            std::filesystem::relative(cookedTexturePath, outputGltfPath.parent_path(), ec);
        if (ec)
        {
            relativeCookedUri = cookedTexturePath;
        }

        return relativeCookedUri.generic_string();
    }

    bool RewriteGltfImageUris(const std::string& sourceText,
                              const std::filesystem::path& sourceRoot,
                              const std::filesystem::path& outputRoot,
                              const std::filesystem::path& sourceGltfPath,
                              const std::filesystem::path& outputGltfPath,
                              const std::unordered_map<std::string, std::string>& textureOutputBySource,
                              std::string& outText,
                              uint32_t& outRewriteCount,
                              std::string& outError)
    {
        size_t imagesStart = 0;
        size_t imagesEnd = 0;
        if (!FindJsonArrayProperty(sourceText, "images", imagesStart, imagesEnd))
        {
            outText = sourceText;
            outRewriteCount = 0;
            outError.clear();
            return true;
        }

        struct Replacement
        {
            size_t begin = 0;
            size_t end = 0;
            std::string value;
        };

        std::vector<Replacement> replacements;
        for (size_t i = imagesStart + 1; i < imagesEnd; ++i)
        {
            if (sourceText[i] != '"')
            {
                continue;
            }

            size_t keyEndQuote = 0;
            std::optional<std::string> key = DecodeJsonString(sourceText, i, keyEndQuote);
            if (!key)
            {
                outError = "Invalid JSON string while scanning images array";
                return false;
            }

            i = keyEndQuote;
            if (*key != "uri")
            {
                continue;
            }

            size_t valueOffset = SkipJsonWhitespace(sourceText, keyEndQuote + 1);
            if (valueOffset >= imagesEnd || sourceText[valueOffset] != ':')
            {
                continue;
            }

            valueOffset = SkipJsonWhitespace(sourceText, valueOffset + 1);
            if (valueOffset >= imagesEnd || sourceText[valueOffset] != '"')
            {
                continue;
            }

            size_t valueEndQuote = 0;
            std::optional<std::string> uri = DecodeJsonString(sourceText, valueOffset, valueEndQuote);
            if (!uri)
            {
                outError = "Invalid JSON uri string while scanning images array";
                return false;
            }

            if (std::optional<std::string> cookedUri =
                    ResolveCookedTextureUri(*uri,
                                            sourceRoot,
                                            outputRoot,
                                            sourceGltfPath,
                                            outputGltfPath,
                                            textureOutputBySource))
            {
                replacements.push_back({valueOffset, valueEndQuote + 1, EncodeJsonString(*cookedUri)});
            }

            i = valueEndQuote;
        }

        if (replacements.empty())
        {
            outText = sourceText;
            outRewriteCount = 0;
            outError.clear();
            return true;
        }

        outText.clear();
        outText.reserve(sourceText.size());
        size_t cursor = 0;
        for (const Replacement& replacement : replacements)
        {
            outText.append(sourceText, cursor, replacement.begin - cursor);
            outText += replacement.value;
            cursor = replacement.end;
        }
        outText.append(sourceText, cursor, std::string::npos);

        outRewriteCount = static_cast<uint32_t>(replacements.size());
        outError.clear();
        return true;
    }

    std::vector<std::filesystem::path> CollectGltfSourceFiles(const std::filesystem::path& sourceRoot,
                                                              bool recursive)
    {
        std::vector<std::filesystem::path> files;
        if (!std::filesystem::exists(sourceRoot) || !std::filesystem::is_directory(sourceRoot))
        {
            return files;
        }

        auto tryAdd = [&files](const std::filesystem::directory_entry& entry)
        {
            if (entry.is_regular_file() && IsGltfSourceFile(entry.path()))
            {
                files.push_back(entry.path());
            }
        };

        if (recursive)
        {
            for (const auto& entry : std::filesystem::recursive_directory_iterator(sourceRoot))
            {
                tryAdd(entry);
            }
        }
        else
        {
            for (const auto& entry : std::filesystem::directory_iterator(sourceRoot))
            {
                tryAdd(entry);
            }
        }

        std::sort(files.begin(), files.end(), [](const auto& lhs, const auto& rhs)
        {
            return lhs.generic_string() < rhs.generic_string();
        });
        return files;
    }

    std::unordered_map<std::string, std::string> BuildCookedTextureOutputMap(
        const RVX::Tools::CookManifest& manifest)
    {
        std::unordered_map<std::string, std::string> textureOutputBySource;
        for (const RVX::Tools::CookManifestEntry& entry : manifest.entries)
        {
            if (entry.type == RVX::Tools::AssetType::Texture && entry.success)
            {
                textureOutputBySource[NormalizeProfilePath(entry.sourcePath)] = entry.outputPath;
            }
        }
        return textureOutputBySource;
    }

    void AppendRuntimeGltfEntry(RVX::Tools::CookManifest& manifest,
                                const std::filesystem::path& sourceRoot,
                                const std::filesystem::path& outputRoot,
                                const std::filesystem::path& sourcePath,
                                const std::filesystem::path& outputPath,
                                const std::vector<std::filesystem::path>& dependencyPaths,
                                bool success,
                                uint32_t rewriteCount,
                                std::string error)
    {
        std::error_code ec;
        RVX::Tools::CookManifestEntry entry;
        entry.sourcePath = ToGenericPathString(std::filesystem::relative(sourcePath, sourceRoot, ec));
        if (ec)
        {
            entry.sourcePath = ToGenericPathString(sourcePath);
        }
        ec.clear();
        entry.outputPath = ToGenericPathString(std::filesystem::relative(outputPath, outputRoot, ec));
        if (ec)
        {
            entry.outputPath = ToGenericPathString(outputPath);
        }
        entry.type = RVX::Tools::AssetType::Mesh;
        entry.success = success;
        entry.error = std::move(error);
        entry.sourceModTime = GetFileWriteTimeTicks(sourcePath);
        if (success && std::filesystem::exists(outputPath))
        {
            entry.outputModTime = GetFileWriteTimeTicks(outputPath);
            entry.outputSize = GetFileSizeBytes(outputPath);
            const std::string runtimeRewriteSettings =
                "settingsSchema=RVX_COOK_SETTINGS_V1\n"
                "assetType=Mesh\n"
                "operation=RuntimeGltfTextureUriRewrite\n"
                "rewriteGltfTextureUris=1\n";
            std::string identityError;
            if (!RVX::Tools::CookManifest::PopulateSuccessfulEntry(
                    entry,
                    sourceRoot,
                    outputRoot,
                    sourcePath,
                    outputPath,
                    {outputPath},
                    dependencyPaths,
                    runtimeRewriteSettings,
                    "RVXCook.RuntimeGltfTextureUriRewrite",
                    identityError))
            {
                entry.success = false;
                entry.error = "Cook manifest v2 identity capture failed: " + identityError;
                entry.dependencyOutputs.clear();
                entry.dependencies.clear();
                entry.artifacts.clear();
                entry.sourceContent = {};
                entry.canonicalCookSettings.clear();
                entry.cookSettingsHash.clear();
                entry.recipeHash.clear();
            }
            else
            {
                entry.warnings.push_back("runtimeGltfTextureUriRewrites=" +
                                         std::to_string(rewriteCount));
            }
        }
        manifest.entries.push_back(std::move(entry));
    }

    void RewriteRuntimeGltfTextureUris(RVX::Tools::CookManifest& manifest,
                                       const std::filesystem::path& sourceRoot,
                                       const std::filesystem::path& outputRoot,
                                       bool recursive)
    {
        const auto textureOutputBySource = BuildCookedTextureOutputMap(manifest);
        std::vector<std::filesystem::path> runtimeDependencyPaths;
        runtimeDependencyPaths.reserve(textureOutputBySource.size());
        for (const auto& [sourcePath, outputPath] : textureOutputBySource)
        {
            (void)sourcePath;
            runtimeDependencyPaths.emplace_back(outputRoot / outputPath);
        }
        std::sort(runtimeDependencyPaths.begin(), runtimeDependencyPaths.end(),
                  [](const std::filesystem::path& lhs, const std::filesystem::path& rhs)
        {
            return lhs.generic_string() < rhs.generic_string();
        });
        runtimeDependencyPaths.erase(
            std::unique(runtimeDependencyPaths.begin(), runtimeDependencyPaths.end(),
                        [](const std::filesystem::path& lhs, const std::filesystem::path& rhs)
            {
                return lhs.generic_string() == rhs.generic_string();
            }),
            runtimeDependencyPaths.end());

        for (const std::filesystem::path& gltfPath : CollectGltfSourceFiles(sourceRoot, recursive))
        {
            std::error_code ec;
            const std::filesystem::path relativeGltf = std::filesystem::relative(gltfPath, sourceRoot, ec);
            if (ec)
            {
                AppendRuntimeGltfEntry(manifest,
                                       sourceRoot,
                                       outputRoot,
                                       gltfPath,
                                       outputRoot / gltfPath.filename(),
                                       {},
                                       false,
                                       0,
                                       "Failed to make glTF path relative to source root: " + ec.message());
                continue;
            }

            const std::filesystem::path outputGltf = outputRoot / relativeGltf;
            std::ifstream in(gltfPath, std::ios::binary);
            if (!in.is_open())
            {
                AppendRuntimeGltfEntry(manifest,
                                       sourceRoot,
                                       outputRoot,
                                       gltfPath,
                                       outputGltf,
                                       {},
                                       false,
                                       0,
                                       "Failed to open source glTF for URI rewrite: " + gltfPath.string());
                continue;
            }

            const std::string sourceText((std::istreambuf_iterator<char>(in)),
                                         std::istreambuf_iterator<char>());

            std::string rewrittenText;
            std::string rewriteError;
            uint32_t rewriteCount = 0;
            if (!RewriteGltfImageUris(sourceText,
                                      sourceRoot,
                                      outputRoot,
                                      gltfPath,
                                      outputGltf,
                                      textureOutputBySource,
                                      rewrittenText,
                                      rewriteCount,
                                      rewriteError))
            {
                AppendRuntimeGltfEntry(manifest,
                                       sourceRoot,
                                       outputRoot,
                                       gltfPath,
                                       outputGltf,
                                       {},
                                       false,
                                       rewriteCount,
                                       rewriteError);
                continue;
            }

            std::filesystem::create_directories(outputGltf.parent_path(), ec);
            if (ec)
            {
                AppendRuntimeGltfEntry(manifest,
                                       sourceRoot,
                                       outputRoot,
                                       gltfPath,
                                       outputGltf,
                                       {},
                                       false,
                                       rewriteCount,
                                       "Failed to create runtime glTF directory: " + ec.message());
                continue;
            }

            std::ofstream out(outputGltf, std::ios::binary);
            if (!out.is_open())
            {
                AppendRuntimeGltfEntry(manifest,
                                       sourceRoot,
                                       outputRoot,
                                       gltfPath,
                                       outputGltf,
                                       {},
                                       false,
                                       rewriteCount,
                                       "Failed to open runtime glTF output: " + outputGltf.string());
                continue;
            }

            out << rewrittenText;
            out.close();
            if (!out)
            {
                AppendRuntimeGltfEntry(manifest,
                                       sourceRoot,
                                       outputRoot,
                                       gltfPath,
                                       outputGltf,
                                       {},
                                       false,
                                       rewriteCount,
                                       "Failed while writing runtime glTF output: " + outputGltf.string());
                continue;
            }

            AppendRuntimeGltfEntry(manifest,
                                   sourceRoot,
                                   outputRoot,
                                   gltfPath,
                                   outputGltf,
                                   runtimeDependencyPaths,
                                   true,
                                   rewriteCount,
                                   {});
        }
    }

    // Separate lab mode so the regular V3 model artifact and its manifest
    // remain independently loadable, even without a geometry companion.
    int CookVirtualGeometry(int argc, char** argv)
    {
        namespace fs = std::filesystem;
        const bool paged = std::string_view(argv[1]) == "--virtual-geometry-pages";
        if (argc != 5 || (std::string_view(argv[4]) != "64" && std::string_view(argv[4]) != "128"))
        {
            std::cerr << "Expected " << argv[1] << " <meshes.rva> <new-directory> <64|128>\n";
            return 1;
        }
        const fs::path input(argv[2]);
        const fs::path output(argv[3]);
        if (!fs::is_regular_file(input) || fs::exists(output))
        {
            std::cerr << "Expected a regular mesh artifact and a fresh output directory\n";
            return 2;
        }
        const auto size = fs::file_size(input);
        if (!size || size > 512ull * 1024 * 1024)
        {
            std::cerr << "Geometry companions require nonempty input up to 512 MiB\n";
            return 2;
        }
        std::ifstream file(input, std::ios::binary);
        std::vector<RVX::uint8> bytes(static_cast<size_t>(size));
        if (!file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)) ||
            file.peek() != std::char_traits<char>::eof() || file.bad())
        {
            std::cerr << "Failed to read complete cooked mesh\n";
            return 2;
        }

        const RVX::uint32 limit = std::string_view(argv[4]) == "64" ? 64u : 128u;
        std::vector<RVX::uint8> companion;
        std::string error;
        RVX::Hash::SHA256Digest directoryDigest{};
        const bool built = paged
            ? RVX::Tools::BuildVirtualGeometryPages(bytes, limit, companion, directoryDigest, error)
            : RVX::Tools::BuildVirtualGeometry(bytes, limit, companion, error);
        if (!built)
        {
            std::cerr << "Virtual geometry rejected: " << error << "\n";
            return 2;
        }
        if (!fs::create_directory(output))
        {
            std::cerr << "Geometry output directory is already in use\n";
            return 3;
        }
        const fs::path temporary = output / "geometry.partial";
        std::ofstream stream(temporary, std::ios::binary);
        stream.write(reinterpret_cast<const char*>(companion.data()),
                     static_cast<std::streamsize>(companion.size()));
        stream.close();
        if (!stream)
        {
            std::cerr << "Failed to write geometry companion\n";
            return 3;
        }
        fs::rename(temporary, output / (paged ? "geometry.rvpages" : "geometry.rvvg"));
        if (paged)
        {
            std::cout << "Mesh SHA-256 " << RVX::Hash::FormatSHA256Digest(
                RVX::Hash::ComputeSHA256(bytes.data(), bytes.size())) << "\n"
                      << "Directory SHA-256 " << RVX::Hash::FormatSHA256Digest(directoryDigest) << "\n";
        }
        std::cout << "Virtual geometry companion written (" << companion.size() << " bytes)\n";
        return 0;
    }

    void PrintUsage()
    {
        std::cout
            << "RVXCook\n"
            << "  --virtual-geometry <meshes.rva> <new-directory> <64|128>   Standalone static leaf companion\n"
            << "  --virtual-geometry-pages <meshes.rva> <new-directory> <64|128>   Independent 64 KiB index pages\n"
            << "  --source <dir>        Source asset directory\n"
            << "  --output <dir>        Cooked asset output directory\n"
            << "  --manifest <path>     Manifest path, defaults to <output>/CookManifest.rvxmanifest\n"
            << "  --profile <path>      Versioned cook profile with path-specific options\n"
            << "    model.material.<ExactName>.transport=anisotropy|sheen|anisotropy+sheen|leaf|solid|subsurface|fiber\n"
            << "    model.material.<ExactName>.transport.<field>=<number> (RGB suffix .red/.green/.blue)\n"
            << "  --shader-catalog <path>\n"
            << "                        Cook the versioned shader program catalog instead of inferring programs from file names\n"
            << "  --shader-backend <DX11|DX12|Vulkan|Metal|OpenGL>\n"
            << "                        Concrete backend selected for --shader-catalog\n"
            << "  --texture-compression <auto|none|bc1|bc3|bc5|bc7>\n"
            << "                        Texture compression profile, defaults to auto\n"
            << "                        Profiles also support mesh.generateTangents,\n"
            << "                        mesh.optimizeMesh, mesh.generateLODs, mesh.lodCount,\n"
            << "                        mesh.lodReductionFactor, and model.material.* ToonLit overrides\n"
            << "  --rewrite-gltf-texture-uris\n"
            << "                        Emit runtime .gltf copies with external image URIs redirected to cooked .rva textures\n"
            << "  --model-only          Cook complete glTF model products and their owned dependencies only\n"
            << "  --non-recursive       Only cook files directly under --source\n"
            << "  --fail-on-errors      Return non-zero when any asset fails to cook\n"
            << "  --help                Show this help\n";
    }

    bool ParseOptions(int argc, char** argv, Options& options)
    {
        for (int i = 1; i < argc; ++i)
        {
            const std::string arg = argv[i];
            const auto requireValue = [&](const char* name) -> const char*
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "Missing value for " << name << "\n";
                    return nullptr;
                }
                return argv[++i];
            };

            if (arg == "--help" || arg == "-h")
            {
                options.showHelp = true;
            }
            else if (arg == "--source")
            {
                const char* value = requireValue("--source");
                if (!value) return false;
                options.sourceRoot = value;
            }
            else if (arg == "--output")
            {
                const char* value = requireValue("--output");
                if (!value) return false;
                options.outputRoot = value;
            }
            else if (arg == "--manifest")
            {
                const char* value = requireValue("--manifest");
                if (!value) return false;
                options.manifestPath = value;
            }
            else if (arg == "--profile")
            {
                const char* value = requireValue("--profile");
                if (!value) return false;
                options.profilePath = value;
            }
            else if (arg == "--shader-catalog")
            {
                const char* value = requireValue("--shader-catalog");
                if (!value) return false;
                options.shaderCatalogPath = value;
            }
            else if (arg == "--shader-backend")
            {
                const char* value = requireValue("--shader-backend");
                if (!value) return false;
                if (!ParseShaderBackend(value, options.shaderBackend))
                {
                    std::cerr << "Unsupported shader backend: " << value << "\n";
                    return false;
                }
            }
            else if (arg == "--texture-compression")
            {
                const char* value = requireValue("--texture-compression");
                if (!value) return false;

                RVX::Tools::TextureCompressionMode mode = RVX::Tools::TextureCompressionMode::Auto;
                if (!ParseTextureCompressionMode(value, mode))
                {
                    std::cerr << "Unsupported texture compression profile: " << value << "\n";
                    return false;
                }

                SetTextureCompressionMode(options.textureOptions, mode);
                options.hasTextureOptions = true;
            }
            else if (arg == "--non-recursive")
            {
                options.recursive = false;
            }
            else if (arg == "--rewrite-gltf-texture-uris")
            {
                options.rewriteGltfTextureUris = true;
            }
            else if (arg == "--model-only")
            {
                options.modelOnly = true;
            }
            else if (arg == "--fail-on-errors")
            {
                options.failOnErrors = true;
            }
            else
            {
                std::cerr << "Unknown argument: " << arg << "\n";
                return false;
            }
        }

        if (options.showHelp)
        {
            return true;
        }

        if (options.sourceRoot.empty())
        {
            std::cerr << "--source is required\n";
            return false;
        }
        if (options.outputRoot.empty())
        {
            std::cerr << "--output is required\n";
            return false;
        }
        if (options.modelOnly && options.rewriteGltfTextureUris)
        {
            std::cerr << "--model-only cannot be combined with --rewrite-gltf-texture-uris\n";
            return false;
        }
        const bool hasShaderCatalog = !options.shaderCatalogPath.empty();
        const bool hasShaderBackend =
            options.shaderBackend != RVX::RHIBackendType::None;
        if (hasShaderCatalog != hasShaderBackend)
        {
            std::cerr << "--shader-catalog and --shader-backend must be specified together\n";
            return false;
        }
        if (hasShaderCatalog &&
            (!options.profilePath.empty() || options.hasTextureOptions ||
             options.rewriteGltfTextureUris || options.modelOnly ||
             !options.recursive))
        {
            std::cerr << "Shader catalog mode cannot be combined with asset cook options\n";
            return false;
        }
        if (options.manifestPath.empty())
        {
            options.manifestPath = options.outputRoot / "CookManifest.rvxmanifest";
        }

        return true;
    }

    RVX::Tools::AssetPipeline CreateDefaultPipeline(bool modelOnly)
    {
        RVX::Tools::AssetPipeline pipeline;
        if (!modelOnly)
        {
            pipeline.RegisterImporter(std::make_unique<RVX::Tools::TextureImporter>());
            pipeline.RegisterImporter(std::make_unique<RVX::Tools::EnvironmentImporter>());
            pipeline.RegisterImporter(std::make_unique<RVX::Tools::ShaderImporter>());
            pipeline.RegisterImporter(std::make_unique<RVX::Tools::AudioImporter>());
            pipeline.RegisterImporter(std::make_unique<RVX::Tools::ParticleEffectImporter>());
        }
        pipeline.RegisterImporter(std::make_unique<RVX::Tools::ModelImporter>());
        return pipeline;
    }
} // namespace

int main(int argc, char** argv)
{
    if (argc > 1 && (std::string_view(argv[1]) == "--virtual-geometry" ||
                     std::string_view(argv[1]) == "--virtual-geometry-pages"))
    {
        try
        {
            return CookVirtualGeometry(argc, argv);
        }
        catch (const std::exception& e)
        {
            std::cerr << "Virtual geometry cook failed: " << e.what() << "\n";
            return 4;
        }
    }

    Options options;
    if (!ParseOptions(argc, argv, options))
    {
        PrintUsage();
        return 1;
    }

    if (options.showHelp)
    {
        PrintUsage();
        return 0;
    }

    CookProfile cookProfile;
    if (!options.profilePath.empty())
    {
        std::string profileError;
        if (!LoadCookProfile(options.profilePath, cookProfile, profileError))
        {
            std::cerr << profileError << "\n";
            return 1;
        }

        if (cookProfile.hasDefaultTextureCompression && !options.hasTextureOptions)
        {
            SetTextureCompressionMode(options.textureOptions, cookProfile.defaultTextureCompression);
            options.hasTextureOptions = true;
        }
    }

    RVX::Log::Initialize();

    try
    {
        if (!options.shaderCatalogPath.empty())
        {
            const RVX::Tools::ShaderProgramCatalogCookResult result =
                RVX::Tools::CookShaderProgramCatalog({
                    options.shaderCatalogPath,
                    options.sourceRoot,
                    options.outputRoot,
                    options.shaderBackend,
                });
            if (!result.success)
            {
                std::cerr << "Shader catalog cook failed: "
                          << result.error << "\n";
                RVX::Log::Shutdown();
                return 2;
            }
            std::cout << "Shader catalog cook complete\n"
                      << "  Catalog: "
                      << std::filesystem::absolute(options.shaderCatalogPath).generic_string()
                      << "\n"
                      << "  Source: "
                      << std::filesystem::absolute(options.sourceRoot).generic_string()
                      << "\n"
                      << "  Output: "
                      << std::filesystem::absolute(options.outputRoot).generic_string()
                      << "\n"
                      << "  Programs: " << result.catalogProgramCount << "\n"
                      << "  Cooked: " << result.cookedProgramCount << "\n"
                      << "  Skipped: " << result.skippedProgramCount << "\n";
            RVX::Log::Shutdown();
            return 0;
        }

        RVX::Tools::AssetPipeline pipeline = CreateDefaultPipeline(options.modelOnly);
        RVX::Tools::AssetPipeline::ImportOptionsProvider optionsProvider;
        RVX::Tools::TextureImportOptions resolvedTextureOptions = options.textureOptions;
        RVX::Tools::MeshImportOptions resolvedMeshOptions = cookProfile.meshOptions;
        RVX::Tools::ModelImportOptions resolvedModelOptions;
        RVX::Tools::EnvironmentImportOptions resolvedEnvironmentOptions;
        if (options.hasTextureOptions ||
            !cookProfile.textureCompressionRules.empty() ||
            cookProfile.hasMeshOptions || cookProfile.hasModelOptions ||
            cookProfile.HasEnvironmentOptions())
        {
            optionsProvider = [&options,
                               &cookProfile,
                               &resolvedTextureOptions,
                               &resolvedMeshOptions,
                               &resolvedEnvironmentOptions,
                               &resolvedModelOptions](const std::filesystem::path& sourcePath,
                                                     RVX::Tools::AssetType assetType) -> const void*
            {
                if (assetType == RVX::Tools::AssetType::Environment)
                {
                    if (!cookProfile.HasEnvironmentOptions())
                        return nullptr;
                    resolvedEnvironmentOptions = cookProfile.environmentOptions;
                    return &resolvedEnvironmentOptions;
                }

                if (assetType == RVX::Tools::AssetType::Mesh)
                {
                    if (!cookProfile.hasMeshOptions)
                    {
                        return nullptr;
                    }

                    resolvedMeshOptions = cookProfile.meshOptions;
                    return &resolvedMeshOptions;
                }

                if (assetType == RVX::Tools::AssetType::Model)
                {
                    if (!cookProfile.hasMeshOptions && !cookProfile.hasModelOptions)
                        return nullptr;
                    resolvedModelOptions = cookProfile.modelOptions;
                    if (cookProfile.hasMeshOptions)
                    {
                        resolvedModelOptions.mesh = cookProfile.meshOptions;
                    }
                    return &resolvedModelOptions;
                }

                if (assetType != RVX::Tools::AssetType::Texture)
                {
                    return nullptr;
                }

                if (!options.hasTextureOptions && cookProfile.textureCompressionRules.empty())
                {
                    return nullptr;
                }

                resolvedTextureOptions = options.textureOptions;
                if (auto profileMode = MatchTextureCompressionRule(cookProfile, options.sourceRoot, sourcePath))
                {
                    SetTextureCompressionMode(resolvedTextureOptions, *profileMode);
                }

                return &resolvedTextureOptions;
            };
        }

        RVX::Tools::AssetPipeline::StagingMutator stagingMutator;
        if (options.rewriteGltfTextureUris || cookProfile.environmentOptions.localIrradiance)
        {
            stagingMutator = [&options, &cookProfile](RVX::Tools::CookManifest& stagedManifest,
                                        const std::filesystem::path& stagingOutputRoot,
                                        std::string& outError)
            {
                if (cookProfile.environmentOptions.localIrradiance &&
                    std::count_if(stagedManifest.entries.begin(), stagedManifest.entries.end(),
                        [](const auto& entry) { return entry.type == RVX::Tools::AssetType::Environment; }) != 1)
                {
                    outError = "environment.localIrradiance requires exactly one HDR/EXR environment";
                    return false;
                }
                if (!options.rewriteGltfTextureUris)
                    return true;
                RewriteRuntimeGltfTextureUris(stagedManifest,
                                              options.sourceRoot,
                                              stagingOutputRoot,
                                              options.recursive);
                if (stagedManifest.GetFailureCount() != 0u)
                {
                    outError = "One or more runtime glTF URI rewrites failed";
                    return false;
                }
                outError.clear();
                return true;
            };
        }

        RVX::Tools::CookManifest manifest =
            pipeline.CookDirectory(options.sourceRoot,
                                   options.outputRoot,
                                   options.recursive,
                                   options.manifestPath,
                                   nullptr,
                                   optionsProvider,
                                   std::move(stagingMutator));

        if (!manifest.manifestError.empty() && manifest.entries.empty())
        {
            std::cerr << "Cook failed: " << manifest.manifestError << "\n";
            RVX::Log::Shutdown();
            return 2;
        }

        if (!manifest.manifestWritten)
        {
            std::cerr << "Cook manifest write failed: " << manifest.manifestError << "\n";
            for (const RVX::Tools::CookManifestEntry& entry : manifest.entries)
            {
                if (!entry.success)
                {
                    std::cerr << "Cook entry failed: source='" << entry.sourcePath
                              << "' output='" << entry.outputPath
                              << "' error='" << entry.error << "'\n";
                }
            }
            RVX::Log::Shutdown();
            return 2;
        }

        std::cout << "Cook complete\n"
                  << "  Source: " << manifest.sourceRoot << "\n"
                  << "  Output: " << manifest.outputRoot << "\n"
                  << "  Manifest: " << std::filesystem::absolute(options.manifestPath).generic_string() << "\n"
                  << "  Entries: " << manifest.entries.size() << "\n"
                  << "  Success: " << manifest.GetSuccessCount() << "\n"
                  << "  Failed: " << manifest.GetFailureCount() << "\n";

        if (options.failOnErrors && manifest.GetFailureCount() > 0)
        {
            for (const RVX::Tools::CookManifestEntry& entry : manifest.entries)
            {
                if (!entry.success)
                {
                    std::cerr << "Cook entry failed: source='" << entry.sourcePath
                              << "' output='" << entry.outputPath
                              << "' error='" << entry.error << "'\n";
                }
            }
            RVX::Log::Shutdown();
            return 3;
        }
    }
    catch (const std::exception& e)
    {
        std::cerr << "Cook failed: " << e.what() << "\n";
        RVX::Log::Shutdown();
        return 4;
    }

    RVX::Log::Shutdown();
    return 0;
}
