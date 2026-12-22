#pragma once

#include "Core/MathTypes.h"
#include "Core/Types.h"
#include "Samples/SampleInfo.h"

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace RVX
{
    struct SampleContext;
    namespace SceneECS { struct SceneEntityRef; }

    enum class SampleShowcaseLightKind : uint8
    {
        Directional,
        Point,
        Spot
    };

    struct SampleShowcaseLight
    {
        SampleShowcaseLightKind kind = SampleShowcaseLightKind::Point;
        Vec3 position{0.0f};
        Vec3 eulerDegrees{0.0f};
        std::optional<Vec3> target;
        Vec3 color{1.0f};
        float32 intensity = 0.0f;
        float32 range = 0.0f;
        float32 innerConeDegrees = 0.0f;
        float32 outerConeDegrees = 0.0f;
        float32 shadowBias = 0.0f;
        bool castsShadows = false;
    };

    struct SampleShowcaseStyle
    {
        float32 exposureEV100 = 0.0f;
        bool bloom = false;
        float32 bloomThreshold = 1.0f;
        float32 bloomIntensity = 1.0f;
        uint32 shadowAtlasResolution = 0;
        uint32 shadowCascadeCount = 0;
        float32 shadowMaxDistance = 0.0f;
        float32 shadowBias = 0.0f;
        float32 shadowFilterRadius = 1.0f;
        float32 cascadeBlendRatio = 0.05f;
        bool softContactHardening = false;
        bool specularAntialiasing = false;
        bool localIrradiance = false;
    };

    struct SampleShowcaseTourKey
    {
        uint32 tick = 0;
        Vec3 cameraOffset{0.0f};
        Vec3 targetOffset{0.0f};
    };

    struct SampleShowcaseDefinition
    {
        std::array<SampleShowcaseStyle, 3> styles;
        std::vector<SampleShowcaseLight> lights;
        std::vector<SampleShowcaseLight> inspectionLights;
        std::vector<SampleShowcaseTourKey> tour;
    };

    [[nodiscard]] bool ParseSampleShowcaseDefinition(
        std::string_view json, SampleShowcaseDefinition& output, std::string& error);
    [[nodiscard]] const SampleShowcaseDefinition* FindSampleShowcaseDefinition(
        std::string_view sampleId, std::string& error);
    [[nodiscard]] const SampleShowcaseStyle& GetSampleShowcaseStyle(
        const SampleShowcaseDefinition& definition, SampleShowcaseProfile profile);
    void ApplySampleShowcaseStyle(SampleContext& context, const SampleShowcaseStyle& style);
    [[nodiscard]] SceneECS::SceneEntityRef CreateSampleShowcaseLight(
        SampleContext& context, const SampleShowcaseLight& light);
    [[nodiscard]] SampleShowcaseTourKey EvaluateSampleShowcaseTour(
        const std::vector<SampleShowcaseTourKey>& tour, uint64 tick) noexcept;
}
