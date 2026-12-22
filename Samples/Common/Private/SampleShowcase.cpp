#include "Samples/SampleShowcase.h"

#include "Samples/SampleContext.h"
#include "Scene/ECS/Fragments.h"
#include "Scene/ECS/RenderFragments.h"
#include "ShowcaseDefinitions.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <stdexcept>
#include <utility>

namespace RVX
{
    namespace
    {
        using Json = nlohmann::json;

        void Require(bool condition, std::string_view diagnostic)
        {
            if (!condition)
            {
                throw std::runtime_error(std::string(diagnostic));
            }
        }

        void ValidateKeys(const Json& object, std::initializer_list<std::string_view> keys)
        {
            Require(object.is_object(), "Expected a showcase object");
            for (auto it = object.begin(); it != object.end(); ++it)
            {
                if (std::find(keys.begin(), keys.end(), it.key()) == keys.end())
                {
                    throw std::runtime_error("Unknown showcase field " + it.key());
                }
            }
        }

        float32 ReadFloat(const Json& value, float32 minimum, float32 maximum)
        {
            Require(value.is_number(), "Expected a numeric showcase value");
            const float64 number = value.get<float64>();
            Require(std::isfinite(number) && number >= minimum && number <= maximum,
                    "Showcase numeric value is out of range");
            return static_cast<float32>(number);
        }

        uint32 ReadUnsigned(const Json& value, uint32 maximum)
        {
            Require(value.is_number_unsigned() && value.get<uint64>() <= maximum,
                    "Showcase unsigned value is out of range");
            return value.get<uint32>();
        }

        Vec3 ReadVec3(const Json& value, float32 minimum, float32 maximum)
        {
            Require(value.is_array() && value.size() == 3, "Expected a three-component showcase value");
            return {ReadFloat(value.at(0), minimum, maximum),
                    ReadFloat(value.at(1), minimum, maximum),
                    ReadFloat(value.at(2), minimum, maximum)};
        }

        SampleShowcaseStyle ReadStyle(const Json& value)
        {
            ValidateKeys(value, {"exposureEV100", "bloom", "bloomThreshold", "bloomIntensity",
                                 "shadowAtlasResolution", "shadowCascadeCount", "shadowMaxDistance",
                                 "shadowBias", "shadowFilterRadius", "cascadeBlendRatio",
                                 "softContactHardening", "specularAntialiasing", "localIrradiance"});
            SampleShowcaseStyle style;
            style.exposureEV100 = ReadFloat(value.at("exposureEV100"), -16.0f, 16.0f);
            style.bloom = value.at("bloom").get<bool>();
            style.bloomThreshold = ReadFloat(value.at("bloomThreshold"), 0.0f, 32.0f);
            style.bloomIntensity = ReadFloat(value.at("bloomIntensity"), 0.0f, 8.0f);
            style.softContactHardening = value.value("softContactHardening", false);
            style.specularAntialiasing = value.value("specularAntialiasing", false);
            style.localIrradiance = value.value("localIrradiance", false);
            if (value.contains("shadowAtlasResolution"))
            {
                style.shadowAtlasResolution = ReadUnsigned(value.at("shadowAtlasResolution"), 8192);
                style.shadowCascadeCount = ReadUnsigned(value.at("shadowCascadeCount"), 4);
                style.shadowMaxDistance = ReadFloat(value.at("shadowMaxDistance"), 1.0f, 1024.0f);
                style.shadowBias = ReadFloat(value.at("shadowBias"), 0.0f, 1.0f);
                style.shadowFilterRadius = ReadFloat(value.at("shadowFilterRadius"), 0.0f, 16.0f);
                style.cascadeBlendRatio = ReadFloat(value.at("cascadeBlendRatio"), 0.0f, 0.5f);
                Require(style.shadowAtlasResolution > 0 &&
                        (style.shadowAtlasResolution & (style.shadowAtlasResolution - 1)) == 0 &&
                        style.shadowCascadeCount > 0, "Invalid showcase shadow atlas or cascade count");
            }
            else
            {
                Require(!style.softContactHardening && !value.contains("shadowCascadeCount") &&
                        !value.contains("shadowMaxDistance") && !value.contains("shadowBias") &&
                        !value.contains("shadowFilterRadius") && !value.contains("cascadeBlendRatio"),
                        "Shadow parameters require a showcase atlas resolution");
            }
            return style;
        }

        std::vector<SampleShowcaseLight> ReadLights(const Json& value)
        {
            Require(value.is_array() && value.size() <= 32, "Invalid showcase light list");
            std::vector<SampleShowcaseLight> lights;
            lights.reserve(value.size());
            for (const Json& entry : value)
            {
                ValidateKeys(entry, {"kind", "position", "eulerDegrees", "target", "color",
                                     "intensity", "range", "innerConeDegrees", "outerConeDegrees",
                                     "shadowBias", "castsShadows"});
                SampleShowcaseLight light;
                const std::string kind = entry.at("kind").get<std::string>();
                if (kind == "point")
                {
                    light.kind = SampleShowcaseLightKind::Point;
                }
                else if (kind == "spot")
                {
                    light.kind = SampleShowcaseLightKind::Spot;
                }
                else
                {
                    Require(kind == "directional", "Unknown showcase light kind");
                    light.kind = SampleShowcaseLightKind::Directional;
                }
                light.position = ReadVec3(entry.at("position"), -8192.0f, 8192.0f);
                light.color = ReadVec3(entry.at("color"), 0.0f, 64.0f);
                light.intensity = ReadFloat(entry.at("intensity"), 0.0f, 1000000.0f);
                light.range = ReadFloat(entry.at("range"), 0.0f, 2048.0f);
                light.innerConeDegrees = ReadFloat(entry.at("innerConeDegrees"), 0.0f, 89.0f);
                light.outerConeDegrees = ReadFloat(entry.at("outerConeDegrees"), 0.0f, 89.0f);
                light.shadowBias = ReadFloat(entry.at("shadowBias"), 0.0f, 1.0f);
                light.castsShadows = entry.at("castsShadows").get<bool>();
                Require(light.innerConeDegrees <= light.outerConeDegrees &&
                        (light.kind != SampleShowcaseLightKind::Spot || light.outerConeDegrees > 0.0f) &&
                        (light.kind == SampleShowcaseLightKind::Directional || light.range > 0.0f),
                        "Invalid range or cone angles for showcase light");
                Require(entry.contains("target") != entry.contains("eulerDegrees"),
                        "Showcase light requires exactly one orientation");
                if (entry.contains("target"))
                {
                    light.target = ReadVec3(entry.at("target"), -8192.0f, 8192.0f);
                    const Vec3 direction = *light.target - light.position;
                    Require(std::hypot(direction.x, direction.z) > 1.0e-5f,
                            "Showcase light target requires a nonvertical direction");
                }
                else
                {
                    light.eulerDegrees = ReadVec3(entry.at("eulerDegrees"), -360.0f, 360.0f);
                }
                lights.push_back(light);
            }
            return lights;
        }

        struct EmbeddedShowcase
        {
            explicit EmbeddedShowcase(std::string_view data)
                : valid(ParseSampleShowcaseDefinition(data, definition, error))
            {
            }
            SampleShowcaseDefinition definition;
            std::string error;
            bool valid = false;
        };
    }

    bool ParseSampleShowcaseDefinition(
        std::string_view json, SampleShowcaseDefinition& output, std::string& error)
    {
        error.clear();
        try
        {
            Require(!json.empty() && json.size() <= 65536, "Showcase definition has an invalid size");
            const Json root = Json::parse(json);
            ValidateKeys(root, {"schemaVersion", "profiles", "lights", "inspectionLights", "tour"});
            Require(ReadUnsigned(root.at("schemaVersion"), 1) == 1, "Unsupported showcase definition version");
            const Json& styles = root.at("profiles");
            ValidateKeys(styles, {"legacy", "realtime", "cinematic"});
            SampleShowcaseDefinition definition;
            constexpr std::array Profiles{SampleShowcaseProfile::Legacy, SampleShowcaseProfile::Realtime,
                                          SampleShowcaseProfile::Cinematic};
            for (SampleShowcaseProfile profile : Profiles)
            {
                definition.styles.at(static_cast<size_t>(profile)) =
                    ReadStyle(styles.at(GetSampleShowcaseProfileName(profile)));
            }
            definition.lights = ReadLights(root.at("lights"));
            definition.inspectionLights = ReadLights(root.at("inspectionLights"));
            const Json& tour = root.at("tour");
            Require(tour.is_array() && tour.size() >= 2 && tour.size() <= 16, "Invalid showcase camera route");
            for (const Json& entry : tour)
            {
                ValidateKeys(entry, {"tick", "cameraOffset", "targetOffset"});
                const uint32 tick = ReadUnsigned(entry.at("tick"), 18000);
                const bool validTick = definition.tour.empty() ? tick == 0 : tick > definition.tour.back().tick;
                Require(validTick, "Showcase camera ticks must start at zero and strictly increase");
                definition.tour.push_back({tick, ReadVec3(entry.at("cameraOffset"), -8.0f, 8.0f),
                                                 ReadVec3(entry.at("targetOffset"), -8.0f, 8.0f)});
            }
            output = std::move(definition);
            return true;
        }
        catch (const std::exception& exception)
        {
            error = exception.what();
            return false;
        }
    }

    const SampleShowcaseDefinition* FindSampleShowcaseDefinition(std::string_view sampleId, std::string& error)
    {
        static const EmbeddedShowcase bistro(ShowcaseDefinitions::Bistro);
        static const EmbeddedShowcase livingRoom(ShowcaseDefinitions::LivingRoom);
        static const EmbeddedShowcase northline(ShowcaseDefinitions::Northline);
        const EmbeddedShowcase* entry = nullptr;
        if (sampleId == "bistro-showcase")
        {
            entry = &bistro;
        }
        else if (sampleId == "authored-living-room")
        {
            entry = &livingRoom;
        }
        else if (sampleId == "roadside-station")
        {
            entry = &northline;
        }
        if (entry == nullptr || !entry->valid)
        {
            error = "Invalid showcase definition for '" + std::string(sampleId) + "'";
            if (entry != nullptr)
            {
                error += " (" + entry->error + ")";
            }
            return nullptr;
        }
        error.clear();
        return &entry->definition;
    }

    const SampleShowcaseStyle& GetSampleShowcaseStyle(
        const SampleShowcaseDefinition& definition, SampleShowcaseProfile profile)
    {
        return definition.styles.at(static_cast<size_t>(profile));
    }

    void ApplySampleShowcaseStyle(SampleContext& context, const SampleShowcaseStyle& style)
    {
        auto& shadows = context.renderSettings.shadows;
        shadows.enabled = style.shadowAtlasResolution != 0;
        shadows.softContactHardening = style.softContactHardening;
        shadows.specularAntialiasing = style.specularAntialiasing;
        if (shadows.enabled)
        {
            shadows.atlasResolution = style.shadowAtlasResolution;
            shadows.cascadeCount = style.shadowCascadeCount;
            shadows.maxDistance = style.shadowMaxDistance;
            shadows.shadowBias = style.shadowBias;
            shadows.filterRadiusTexels = style.shadowFilterRadius;
            shadows.cascadeBlendRatio = style.cascadeBlendRatio;
        }
        auto& post = context.renderSettings.postProcess;
        post.enabled = true;
        post.enableVelocityOutput = true;
        post.antiAliasingMode = RenderAntiAliasingMode::TAA;
        post.ambientOcclusion.enabled = true;
        post.enableSSR = true;
        post.enableBloom = style.bloom;
        post.bloomThreshold = style.bloomThreshold;
        post.bloomIntensity = style.bloomIntensity;
        post.toneMappingOperator = RenderToneMappingOperator::ACES;
        post.exposureSettings.mode = RenderExposureMode::ManualEV100;
        post.exposureSettings.manualEV100 = style.exposureEV100;
    }

    SceneECS::SceneEntityRef CreateSampleShowcaseLight(SampleContext& context, const SampleShowcaseLight& source)
    {
        SceneECS::RuntimeEntityDesc entity;
        entity.localTransform.translation = source.position;
        entity.localTransform.rotation = source.target
            ? Mat4ToQuat(glm::inverse(glm::lookAt(source.position, *source.target, Vec3(0.0f, 1.0f, 0.0f))))
            : QuatFromEuler(Vec3(radians(source.eulerDegrees.x), radians(source.eulerDegrees.y),
                                 radians(source.eulerDegrees.z)));
        const bool directional = source.kind == SampleShowcaseLightKind::Directional;
        const SceneECS::Light light{
            .type = directional ? SceneECS::LightType::Directional :
                (source.kind == SampleShowcaseLightKind::Spot ? SceneECS::LightType::Spot : SceneECS::LightType::Point),
            .color = source.color,
            .intensity = source.intensity,
            .intensityUnit = directional ? SceneECS::LightIntensityUnit::Lux : SceneECS::LightIntensityUnit::Candela,
            .range = source.range,
            .innerConeRadians = radians(source.innerConeDegrees),
            .outerConeRadians = radians(source.outerConeDegrees),
            .shadowBias = source.shadowBias,
            .castsShadows = source.castsShadows};
        return context.sceneLifetime.CreateAndAdoptWithFragments(entity, light, SceneECS::Visibility{});
    }

    SampleShowcaseTourKey EvaluateSampleShowcaseTour(
        const std::vector<SampleShowcaseTourKey>& tour, uint64 tick) noexcept
    {
        if (tour.empty())
        {
            return {};
        }
        const auto next = std::upper_bound(tour.begin(), tour.end(), tick,
            [](uint64 frame, const SampleShowcaseTourKey& key) { return frame < key.tick; });
        if (next == tour.begin())
        {
            return tour.front();
        }
        if (next == tour.end())
        {
            return tour.back();
        }
        const SampleShowcaseTourKey& previous = *(next - 1);
        const float32 phase = static_cast<float32>(tick - previous.tick) /
                              static_cast<float32>(next->tick - previous.tick);
        const float32 weight = phase * phase * (3.0f - 2.0f * phase);
        return {static_cast<uint32>(tick),
                glm::mix(previous.cameraOffset, next->cameraOffset, weight),
                glm::mix(previous.targetOffset, next->targetOffset, weight)};
    }
}
