#pragma once

#include "Core/Types.h"

#if defined(RVX_BAY_RENDER_OWNER)
#include "Render/Passes/RenderPassRecordContext.h"
#endif

#include <atomic>
#include <cmath>

namespace RVX::Bay
{
    constexpr float32 RVX_KEY_CANDELA = 300.0f;
    constexpr float32 RVX_KEY_RANGE = 7.0f;
    constexpr float32 RVX_KEY_INNER_DEGREES = 20.65f;
    constexpr float32 RVX_KEY_OUTER_DEGREES = 35.0f;
    constexpr float32 RVX_KEY_TURN_DEGREES = 8.0f;

    enum class LampMode : uint8 { Invalid, Static, Cycle, Off };

    struct LampPhase
    {
        float32 candela = RVX_KEY_CANDELA;
        bool turned = false;
    };

    [[nodiscard]] constexpr LampPhase Phase(LampMode mode, uint64 tick) noexcept
    {
        if (mode == LampMode::Off || (mode == LampMode::Cycle && tick >= 20 && tick < 35))
            return {0.0f, false};
        if (mode == LampMode::Cycle && tick >= 35 && tick < 50)
            return {RVX_KEY_CANDELA / 2, false};
        return {RVX_KEY_CANDELA, mode == LampMode::Cycle && tick >= 65 && tick < 90};
    }

    // Single-scene qualification process. The sample resolves the value from
    // its living SceneEntityRef once. The render thread never touches the ECS.
    inline std::atomic<uint64> s_scene{0};
    inline std::atomic<uint64> s_light{0};

    [[nodiscard]] inline bool PublishLamp(uint64 scene, uint64 id) noexcept
    {
        if (!scene || !id || s_light.load(std::memory_order_acquire))
            return false;
        s_scene.store(scene, std::memory_order_relaxed);
        s_light.store(id, std::memory_order_release);
        return true;
    }

#if defined(RVX_BAY_RENDER_OWNER)
    [[nodiscard]] inline bool Select(const RenderPassRecordContext& context,
                                     LightingLightCandidate& out)
    {
        out = {};
        const uint64 id = s_light.load(std::memory_order_acquire);
        const auto& plan = context.lightingPlan;
        if (!id || s_scene.load(std::memory_order_relaxed) != context.featureViewIdentity.sceneRuntimeId ||
            !plan || !plan->IsValid() || plan->GetFrameIdentity() != context.featureFrameIdentity ||
            plan->GetViewIdentity() != context.featureViewIdentity ||
            plan->GetFrameIdentity().frameSequence != context.identity.frameSequence ||
            !context.lightingResources ||
            context.lightingResources->lightingPlanIdentity != plan->GetIdentityHash() ||
            plan->GetCapacityEvidence().overflowed)
            return false;

        const LightingLightCandidate* light = nullptr;
        for (const auto& candidate : plan->GetLocalLights())
        {
            if (candidate.lightId == id)
            {
                if (light)
                    return false;
                light = &candidate;
            }
        }
        if (const auto* primary = plan->GetPrimaryDirectionalLight(); primary && primary->lightId == id)
            return false;

        LightingLightCandidate darkWitness;
        if (!light)
        {
            // The ordinary plan excludes zero-strength local lights. Only
            // recover an exact zero from this frame's retained Scene value.
            // Consumers distinguish this case by normalizedIntensity == 0.
            const auto* scene = context.renderScene;
            if (!scene || scene->GetView().identity != context.featureViewIdentity)
                return false;
            const auto& header = scene->GetAcceptedHeader();
            if (RenderFrameIdentity{header.sequence, header.requiredSceneRevision,
                                    header.surfaceGeneration, header.configurationRevision} !=
                context.featureFrameIdentity)
                return false;

            const RenderLight* source = nullptr;
            for (const auto& candidate : scene->GetLights())
            {
                if (candidate.lightId == id)
                {
                    if (source)
                        return false;
                    source = &candidate;
                }
            }
            if (!source || source->type != RenderLight::Type::Spot || source->intensity != 0.0f ||
                source->castsShadow || source->colorTemperatureKelvin ||
                source->intensityUnit != RenderLightIntensityUnit::Candela ||
                source->canonicalIntensityUnit != RenderLightIntensityUnit::Candela ||
                !IsRenderLayerVisible(source->layerMask, scene->GetView().cullingMask))
                return false;

            darkWitness.lightId = source->lightId;
            darkWitness.type = RenderLightType::Spot;
            darkWitness.position = source->position;
            darkWitness.direction = source->direction;
            darkWitness.color = source->color;
            darkWitness.normalizedIntensity = source->intensity;
            darkWitness.range = source->range;
            darkWitness.innerConeRadians = source->innerConeAngle;
            darkWitness.outerConeRadians = source->outerConeAngle;
            darkWitness.layerMask = source->layerMask;
            darkWitness.castsShadows = source->castsShadow;
            light = &darkWitness;
        }
        else if (light->normalizedIntensity != RVX_KEY_CANDELA / 2 &&
                 light->normalizedIntensity != RVX_KEY_CANDELA)
        {
            return false;
        }

        if (light->type != RenderLightType::Spot ||
            light->position != Vec3(-1.9f, 3.52f, 1.7f) ||
            light->color != Vec3(1.0f, 0.83f, 0.64f) || light->range != RVX_KEY_RANGE ||
            !(std::abs(light->innerConeRadians - glm::radians(RVX_KEY_INNER_DEGREES)) <= 1.0e-6f) ||
            !(std::abs(light->outerConeRadians - glm::radians(RVX_KEY_OUTER_DEGREES)) <= 1.0e-6f) ||
            light->castsShadows != (light->normalizedIntensity > 0.0f))
            return false;

        const Vec3 axis = glm::normalize(Vec3(1.9f, -2.77f, -1.0f));
        const float32 turn = glm::radians(RVX_KEY_TURN_DEGREES);
        const Vec3 rotated(std::cos(turn) * axis.x + std::sin(turn) * axis.z,
                           axis.y, -std::sin(turn) * axis.x + std::cos(turn) * axis.z);
        const float32 baseError = glm::length(light->direction - axis);
        const float32 turnError = glm::length(light->direction - rotated);
        if (!std::isfinite(baseError) || !std::isfinite(turnError) ||
            (baseError > 1.0e-5f && turnError > 1.0e-5f))
            return false;
        out = *light;
        return true;
    }
#endif
}
