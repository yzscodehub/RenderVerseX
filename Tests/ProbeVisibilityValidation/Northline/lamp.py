"""Bind the real Northline inspection spotlight in the isolated validation host."""


def replace_one(source: str, anchor: str, value: str) -> str:
    if source.count(anchor) != 1:
        raise ValueError(f"Expected exactly one Northline lamp anchor {anchor[:70]!r}")
    return source.replace(anchor, value)


def scenario(source: str) -> str:
    source = '#include "BayLamp.h"\n#include "RenderExtraction/EcsFrozenSceneBridge.h"\n\n' + source
    source = replace_one(source, "#include <cmath>", "#include <cmath>\n#include <cstdio>\n#include <cstdlib>\n#include <string_view>")
    source = replace_one(
        source,
        "bool RoadsideStationSample::Setup(SampleContext& context, std::string& outError)",
        """namespace
{
    SceneECS::SceneEntityRef s_keyLamp{};
    Quat s_keyOrientation{1.0f, 0.0f, 0.0f, 0.0f};
    Bay::LampMode s_keyMode = Bay::LampMode::Invalid;

    Bay::LampMode ReadBayLampMode()
    {
        char value[16]{};
        size_t length = 0;
        if (getenv_s(&length, value, sizeof(value), "RVX_G28_MODE") || !length)
            return Bay::LampMode::Invalid;
        const std::string_view mode(value);
        if (mode == "static") return Bay::LampMode::Static;
        if (mode == "cycle") return Bay::LampMode::Cycle;
        if (mode == "off") return Bay::LampMode::Off;
        return Bay::LampMode::Invalid;
    }
}

bool ApplyBayLampTick(SampleContext& context, uint64 tick)
{
    if (!s_keyLamp.IsValid() || s_keyMode == Bay::LampMode::Invalid ||
        context.scene.GetEntityRef(s_keyLamp.entity) != s_keyLamp)
        return false;
    const auto& registry = context.scene.GetRegistry();
    const auto* oldLight = registry.TryGet<SceneECS::Light>(s_keyLamp.entity);
    const auto* oldPose = registry.TryGet<SceneECS::LocalTransform>(s_keyLamp.entity);
    if (!oldLight || !oldPose || oldLight->type != SceneECS::LightType::Spot ||
        oldLight->intensityUnit != SceneECS::LightIntensityUnit::Candela ||
        oldLight->color != Vec3(1.0f, 0.83f, 0.64f) || oldLight->colorTemperatureKelvin ||
        oldLight->range != Bay::RVX_KEY_RANGE || oldPose->translation != Vec3(-1.9f, 3.52f, 1.7f) ||
        std::abs(oldLight->innerConeRadians - glm::radians(Bay::RVX_KEY_INNER_DEGREES)) > 1.0e-6f ||
        std::abs(oldLight->outerConeRadians - glm::radians(Bay::RVX_KEY_OUTER_DEGREES)) > 1.0e-6f)
        return false;

    const auto phase = Bay::Phase(s_keyMode, tick);
    auto light = *oldLight;
    auto pose = *oldPose;
    light.intensity = phase.candela;
    light.castsShadows = phase.candela > 0.0f;
    pose.rotation = phase.turned
        ? glm::angleAxis(glm::radians(Bay::RVX_KEY_TURN_DEGREES), Vec3(0.0f, 1.0f, 0.0f)) * s_keyOrientation
        : s_keyOrientation;
    const bool poseChanged = pose.rotation != oldPose->rotation;
    const bool lightChanged = light.intensity != oldLight->intensity || light.castsShadows != oldLight->castsShadows;
    if (poseChanged && !context.scene.SetLocalTransform(s_keyLamp.entity, pose))
        return false;
    if (lightChanged && !context.scene.SetFragment(s_keyLamp.entity, light))
        return false;
    return true;
}

bool RoadsideStationSample::Setup(SampleContext& context, std::string& outError)""",
    )
    source = replace_one(
        source,
        "    ApplySampleShowcaseStyle(context, style);",
        """    // Bind the authored entry by the entity actually created above.
    // The frozen scene derives its render identity with the same bridge.
    const auto ref = m_inspectionLights[0];
    s_keyMode = ReadBayLampMode();
    const auto* pose = context.scene.GetRegistry().TryGet<SceneECS::LocalTransform>(ref.entity);
    const auto* sourceLight = context.scene.GetRegistry().TryGet<SceneECS::Light>(ref.entity);
    if (context.options.viewBookmarkId != "bay" || !ref.IsValid() ||
        s_keyMode == Bay::LampMode::Invalid || !pose || !sourceLight ||
        sourceLight->intensity != Bay::RVX_KEY_CANDELA || !sourceLight->castsShadows)
    {
        outError = "Could not bind the exact Northline Bay inspection spotlight";
        Shutdown(context);
        return false;
    }
    s_keyLamp = ref;
    s_keyOrientation = pose->rotation;
    const uint64 renderId = EcsFrozenSceneBridge::DeriveRenderId(SceneECS::MakeFrozenSceneObjectId(
        ref.sceneRuntimeId, ref.entity, SceneECS::FrozenSceneObjectType::Light));
    if (!ApplyBayLampTick(context, 1) || !Bay::PublishLamp(ref.sceneRuntimeId.GetValue(), renderId))
    {
        outError = "Could not initialize the Northline spotlight trial";
        Shutdown(context);
        return false;
    }
    std::printf("G28Lamp %llu %llu %llu\\n",
                static_cast<unsigned long long>(ref.sceneRuntimeId.GetValue()),
                static_cast<unsigned long long>(ref.entity.GetPackedValue()),
                static_cast<unsigned long long>(renderId));
    if (s_keyMode == Bay::LampMode::Off)
        m_totalCandela -= Bay::RVX_KEY_CANDELA;
    ApplySampleShowcaseStyle(context, style);""",
    )
    return source


def runner(source: str) -> str:
    source = replace_one(
        source,
        "    int SampleRunner::Run(int argc, char* argv[]) const",
        """    bool ApplyBayLampTick(SampleContext&, uint64);
    int SampleRunner::Run(int argc, char* argv[]) const""",
    )
    source = replace_one(
        source,
        "                    const uint64 nextLogicalTick =",
        """
                    if (deterministicEpochActive &&
                        (ahead || !ApplyBayLampTick(context, deterministicTick + 1)))
                    {
                        error = "Northline Bay lost its deterministic ECS light";
                        engine.RequestShutdown();
                        break;
                    }
                    const uint64 nextLogicalTick =""",
    )
    source = replace_one(
        source,
        "                        if (qualificationTargetFrame && waitResult.Reached())",
        """
                        if (deterministicEpochActive && waitResult.Reached())
                            std::printf("G28Tick %llu %llu\\n",
                                static_cast<unsigned long long>(deterministicTick),
                                static_cast<unsigned long long>(targetSequence));
                        if (qualificationTargetFrame && waitResult.Reached())""",
    )
    return "#include <cstdio>\n" + source
