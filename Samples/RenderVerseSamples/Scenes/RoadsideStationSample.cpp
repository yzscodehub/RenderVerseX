#include "Scenes/RoadsideStationSample.h"

#include "Core/MathTypes.h"
#include "Runtime/Input/InputSubsystem.h"
#include "Samples/SampleContext.h"
#include "Samples/SampleRenderPathPolicy.h"
#include "Samples/SampleRenderQualityDiagnostics.h"
#include "Samples/SampleShowcase.h"
#include "Scene/ECS/Fragments.h"
#include "Scene/ECS/RenderFragments.h"

#include <algorithm>
#include <cmath>

namespace RVX
{
namespace
{
    constexpr Vec2 ForecourtSpawn{6.0f, 11.0f};
    constexpr Vec2 OfficeWaypoint{6.0f, 0.02f};
    constexpr Vec2 InspectionWaypoint{3.08f, 0.02f};
    constexpr Vec2 InspectionSwitch{3.9f, -1.0f};
    constexpr float WalkSpeed = 2.65f;
    constexpr float EyeHeight = 1.65f;
    constexpr float TurnSpeed = 2.4f;
    constexpr float LookAtCarYaw = -1.570796327f;
    constexpr float FixedPi = 3.141592654f;
    constexpr uint32 SwitchOnTick = 390;
    constexpr uint32 SwitchOffTick = 540;
    constexpr uint32 DepartTick = 552;
    constexpr uint32 EndTick = 900;

    constexpr float RVX_PORSCHE_SCALE = 0.69f;
    constexpr float RVX_PORSCHE_SOURCE_FLOOR = 0.09487f;

    struct PropPlacement
    {
        const char* assetId;
        Vec3 floorCenter;
    };

    const std::array<PropPlacement, 7> StationProps{{
        {"workshop-tool-cart-cooked-v1", {-1.24f, 0.0f, -3.43f}},
        {"workshop-metal-tool-chest-cooked-v1", {-3.35f, 0.0f, -4.53f}},
        {"workshop-old-tyre-cooked-v1", {-0.65f, 0.0f, -4.91f}},
        {"workshop-industrial-wall-lamp-cooked-v1", {-0.95f, 2.04f, -4.93f}},
        {"workshop-shelf-01-cooked-v1", {-1.62f, 0.0f, -4.86f}},
        {"workshop-metal-toolbox-cooked-v1", {1.55f, 1.1165f, -4.40f}},
        {"service-bay-bench-v1", {2.0f, 0.0f, -4.47f}},
    }};

    bool Within(const Vec2& p, float left, float right, float back, float front) noexcept
    {
        return p.x >= left && p.x <= right && p.y >= back && p.y <= front;
    }

    // These walkable footprints mirror the authored ground, walls, and two real
    // door openings. The doorway margins reserve space around the first-person eye.
    bool CanStand(const Vec2& p) noexcept
    {
        // Include the bases and room for a player to pass without clipping them.
        for (float x : {-4.9f, 3.64f, 8.32f})
        {
            if (Within(p, x - 0.45f, x + 0.45f, 6.36f, 7.26f))
                return false;
        }
        for (const Vec2& bollard : {Vec2{-6.02f, 6.84f}, Vec2{8.12f, 6.88f}, Vec2{8.12f, 3.18f}})
        {
            const Vec2 offset = p - bollard;
            if (glm::dot(offset, offset) <= 0.38f * 0.38f)
                return false;
        }
        const bool forecourt = Within(p, -8.6f, 11.6f, 3.22f, 14.6f);
        const bool shopApron = Within(p, -4.78f, 3.78f, 2.0f, 3.4f);
        const bool shop = Within(p, -4.78f, 3.78f, -4.7f, 2.22f) &&
                          !Within(p, -1.33f, 1.33f, -2.46f, 2.38f) &&
                          !Within(p, -3.95f, 3.98f, -4.7f, -4.02f) &&
                          !Within(p, -2.05f, -0.42f, -4.02f, -2.92f) &&
                          !Within(p, -4.78f, -3.81f, -4.04f, -1.5f);
        const bool office = Within(p, 4.22f, 7.78f, -2.78f, 2.78f) &&
                            !Within(p, 6.88f, 7.78f, -2.23f, 0.34f);
        const bool frontDoor = Within(p, 5.54f, 6.46f, 2.65f, 3.35f);
        const bool sideDoor = Within(p, 3.68f, 4.32f, -0.44f, 0.48f);
        return forecourt || shopApron || shop || office || frontDoor || sideDoor;
    }

    bool NearSwitch(const Vec2& position) noexcept
    {
        const Vec2 displacement = position - InspectionSwitch;
        return position.x < 4.0f && glm::dot(displacement, displacement) <= 1.75f * 1.75f;
    }

    float ApproachAngle(float current, float desired, float allowance) noexcept
    {
        const float difference = std::remainder(desired - current, 2.0f * FixedPi);
        return std::clamp(difference, -allowance, allowance);
    }
}

const SampleInfo& RoadsideStationSample::GetInfo() const noexcept
{
    static const SampleInfo info = []
    {
        SampleInfo value{"roadside-station", "Northline Inspection Bay",
            "Photograph the Porsche under inspection lighting or walk in from the wet forecourt",
            "courtyard-porsche-v1", SampleAssetPolicy::Fixed,
            "courtyard-environment-v1", SampleEnvironmentPolicy::Required, true,
            SampleRenderPath::Auto, {"roadside-station-v1"}};
        for (const PropPlacement& prop : StationProps)
        {
            value.additionalDefaultAssetIds.emplace_back(prop.assetId);
        }
        value.requiredCookedAssetIds = value.additionalDefaultAssetIds;
        value.requiredCookedAssetIds.push_back(value.defaultAssetId);
        value.requiredCookedAssetIds.push_back(value.defaultEnvironmentId);
        return value;
    }();
    return info;
}

bool RoadsideStationSample::Setup(SampleContext& context, std::string& outError)
{
    m_showcaseDefinition = FindSampleShowcaseDefinition(GetInfo().id, outError);
    if (m_showcaseDefinition == nullptr)
    {
        return false;
    }
    if (m_showcaseDefinition->inspectionLights.size() != m_inspectionLights.size())
    {
        outError = "Northline inspection lighting requires exactly five authored fixtures";
        return false;
    }
    const SampleShowcaseStyle& style = GetSampleShowcaseStyle(
        *m_showcaseDefinition, context.options.showcaseProfile);
    m_exposureEV100 = style.exposureEV100;
    m_play = context.options.viewBookmarkId == "play";
    m_walkthrough = context.options.viewBookmarkId == "walkthrough";
    m_renderPath = context.options.renderPath;
    m_position = ForecourtSpawn;
    m_yaw = 0.0f;
    m_pitch = 0.0f;
    m_error.clear();
    m_liveCommand = {};
    m_walkthroughTick = 0;
    m_toggleCount = 0;
    m_epochStarted = false;
    m_enteredOffice = false;
    m_enteredBay = false;
    m_switchReached = false;
    m_returnedToForecourt = false;
    m_boundsDiagnostics.clear();
    m_placed = false;

    if (!ApplySampleRenderPathPolicy(m_renderPath, context.renderSettings.gpuCulling, outError))
        return false;

    const SampleInfo& info = GetInfo();
    std::vector<std::string> expectedIds{info.defaultAssetId};
    expectedIds.insert(expectedIds.end(), info.additionalDefaultAssetIds.begin(),
                       info.additionalDefaultAssetIds.end());
    if (context.options.modelAssetIds != expectedIds)
    {
        outError = "Northline requires its fixed cooked models in placement order";
        return false;
    }
    SampleEnvironmentLoadOptions environmentOptions;
    environmentOptions.quality = context.options.quality;
    environmentOptions.smoke = context.options.smoke;
    if (!context.environments.RequestByAssetId(
            info.defaultEnvironmentId, environmentOptions, m_environment, outError))
    {
        Shutdown(context);
        return false;
    }

    for (const SampleShowcaseLight& light : m_showcaseDefinition->lights)
    {
        if (!CreateSampleShowcaseLight(context, light).IsValid())
        {
            outError = "Could not create the station's ambient fixtures";
            Shutdown(context);
            return false;
        }
    }
    for (size_t i = 0; i < m_inspectionLights.size(); ++i)
    {
        m_inspectionLights[i] = CreateSampleShowcaseLight(
            context, m_showcaseDefinition->inspectionLights[i]);
        if (!m_inspectionLights[i].IsValid())
        {
            outError = "Could not create the inspection lights";
            Shutdown(context);
            return false;
        }
    }
    if (!SetInspectionLights(context, !ControlsCameraPose()) ||
        (ControlsCameraPose() && !WriteCamera(context)))
    {
        outError = "Could not initialize the station lights or first-person camera";
        Shutdown(context);
        return false;
    }

    ApplySampleShowcaseStyle(context, style);
    return true;
}

bool RoadsideStationSample::BeginDeterministicEpoch(SampleContext& context, std::string& outError)
{
    if (!m_walkthrough)
        return true;

    m_position = ForecourtSpawn;
    m_yaw = 0.0f;
    m_pitch = 0.0f;
    if (!SetInspectionLights(context, false) || !WriteCamera(context))
    {
        outError = "Could not reset the station before its deterministic walkthrough";
        return false;
    }
    m_epochStarted = true;
    m_walkthroughTick = 0;
    m_toggleCount = 0;
    m_enteredOffice = false;
    m_enteredBay = false;
    m_switchReached = false;
    m_returnedToForecourt = false;
    return true;
}

bool RoadsideStationSample::ControlsCameraPose() const noexcept
{
    return m_play || m_walkthrough;
}

void RoadsideStationSample::OnInput(SampleContext& context)
{
    if (!m_play || context.input == nullptr)
        return;

    auto& input = *context.input;
    const auto axis = [&input](int positive, int negative)
    {
        return static_cast<float>(input.IsKeyDown(positive)) -
               static_cast<float>(input.IsKeyDown(negative));
    };
    m_liveCommand.move = {axis(HAL::Key::D, HAL::Key::A), axis(HAL::Key::W, HAL::Key::S)};
    m_liveCommand.yawDelta = axis(HAL::Key::Right, HAL::Key::Left);
    m_liveCommand.pitchDelta = axis(HAL::Key::Up, HAL::Key::Down);
    m_liveCommand.useSwitch = input.IsKeyPressed(HAL::Key::E);
}

RoadsideStationSample::PlayerCommand RoadsideStationSample::WalkthroughCommand(float deltaTime) const
{
    PlayerCommand command;
    const bool leaving = m_walkthroughTick >= DepartTick;
    const Vec2 waypoint = leaving
        ? (m_position.x < OfficeWaypoint.x - 0.001f ? OfficeWaypoint : ForecourtSpawn)
        : (m_position.y > OfficeWaypoint.y + 0.001f ? OfficeWaypoint : InspectionWaypoint);
    const bool walking = m_walkthroughTick < SwitchOnTick || leaving;
    const Vec2 offset = waypoint - m_position;
    const float distance = glm::length(offset);
    const bool move = walking && distance > 0.001f;
    // On the apron, back up while turning toward the station for the final
    // frame. Inside, face the actual direction of travel through each opening.
    const bool lookingBackAtStation = leaving && m_position.y > 8.8f;
    const float desiredYaw = move && !lookingBackAtStation
        ? std::atan2(offset.x, -offset.y)
        : (leaving ? 0.0f : LookAtCarYaw);
    command.yawDelta = ApproachAngle(m_yaw, desiredYaw, TurnSpeed * deltaTime);
    command.pitchDelta = std::clamp(-0.12f - m_pitch, -TurnSpeed * deltaTime, TurnSpeed * deltaTime);
    if (move)
    {
        const float yaw = m_yaw + command.yawDelta;
        const Vec2 right{std::cos(yaw), std::sin(yaw)};
        const Vec2 forward{std::sin(yaw), -std::cos(yaw)};
        // Express the replay's movement as the same two local axes as WASD.
        const Vec2 axes = offset / std::max(distance, WalkSpeed * deltaTime);
        command.move = {glm::dot(axes, right), glm::dot(axes, forward)};
    }
    command.useSwitch = m_walkthroughTick == SwitchOnTick || m_walkthroughTick == SwitchOffTick;
    return command;
}

bool RoadsideStationSample::ApplyPlayerCommand(SampleContext& context,
                                               const PlayerCommand& command, float deltaTime)
{
    if (!std::isfinite(deltaTime) || deltaTime <= 0.0f)
        return false;

    deltaTime = std::min(deltaTime, 0.05f);
    const Vec2 previous = m_position;
    const float previousYaw = m_yaw;
    const float previousPitch = m_pitch;
    m_yaw = std::remainder(m_yaw + command.yawDelta, 2.0f * FixedPi);
    m_pitch = std::clamp(m_pitch + command.pitchDelta, -1.35f, 1.35f);
    const Vec2 move = command.move / std::max(1.0f, glm::length(command.move));
    const Vec2 right{std::cos(m_yaw), std::sin(m_yaw)};
    const Vec2 forward{std::sin(m_yaw), -std::cos(m_yaw)};
    const Vec2 step = (right * move.x + forward * move.y) * (WalkSpeed * deltaTime);
    if (CanStand({m_position.x + step.x, m_position.y}))
        m_position.x += step.x;
    if (CanStand({m_position.x, m_position.y + step.y}))
        m_position.y += step.y;

    m_enteredOffice |= previous.y >= 3.0f && m_position.y < 3.0f &&
                       m_position.x >= 5.54f && m_position.x <= 6.46f;
    m_enteredBay |= m_enteredOffice && previous.x >= 4.0f && m_position.x < 4.0f &&
                    Within(m_position, 3.68f, 4.0f, -0.44f, 0.48f);
    m_switchReached |= m_enteredBay && NearSwitch(m_position);
    if (command.useSwitch && NearSwitch(m_position))
    {
        if (!SetInspectionLights(context, !m_lightsEnabled))
            return false;
        ++m_toggleCount;
    }
    m_returnedToForecourt |= m_switchReached && m_position.y > 7.0f;

    return (m_position == previous && m_yaw == previousYaw && m_pitch == previousPitch) ||
           WriteCamera(context);
}

bool RoadsideStationSample::SetInspectionLights(SampleContext& context, bool enabled)
{
    const auto& registry = context.scene.GetRegistry();
    std::array<SceneECS::Light, std::tuple_size_v<decltype(m_inspectionLights)>> previous;
    for (size_t i = 0; i < m_inspectionLights.size(); ++i)
    {
        const auto entity = m_inspectionLights[i].entity;
        const auto* current = registry.TryGet<SceneECS::Light>(entity);
        if (current == nullptr)
            return false;
        previous[i] = *current;
    }

    for (size_t i = 0; i < m_inspectionLights.size(); ++i)
    {
        auto next = previous[i];
        next.intensity = enabled ? m_showcaseDefinition->inspectionLights[i].intensity : 0.0f;
        next.castsShadows = enabled && m_showcaseDefinition->inspectionLights[i].castsShadows;
        if (!context.scene.SetFragment(m_inspectionLights[i].entity, next))
        {
            for (size_t applied = 0; applied < i; ++applied)
            {
                static_cast<void>(context.scene.SetFragment(
                    m_inspectionLights[applied].entity, previous[applied]));
            }
            return false;
        }
    }

    float totalCandela = 0.0f;
    for (size_t i = 0; i < m_inspectionLights.size(); ++i)
    {
        const auto* published = registry.TryGet<SceneECS::Light>(m_inspectionLights[i].entity);
        const float expected = enabled ? m_showcaseDefinition->inspectionLights[i].intensity : 0.0f;
        if (published == nullptr || published->intensity != expected ||
            published->castsShadows != (enabled && m_showcaseDefinition->inspectionLights[i].castsShadows))
            return false;
        totalCandela += published->intensity;
    }
    m_totalCandela = totalCandela;
    m_lightsEnabled = enabled;
    return true;
}

bool RoadsideStationSample::WriteCamera(SampleContext& context) const
{
    return context.cameras.SetPose(context.camera,
        {.position = {m_position.x, EyeHeight, m_position.y},
         .rotation = QuatFromEuler(Vec3(m_pitch, -m_yaw, 0.0f))});
}

bool RoadsideStationSample::PlaceReadyModels(SampleContext& context, std::string& outError)
{
    const auto& registry = context.scene.GetRegistry();
    std::array<SceneECS::LocalTransform, StationProps.size() + 2> placements;
    std::vector<std::string> diagnostics;
    diagnostics.reserve(m_models.size());
    for (size_t i = 0; i < m_models.size(); ++i)
    {
        const auto& model = m_models[i];
        AABB bounds;
        if (!TryComputeSampleModelRenderableWorldBounds(model, context.scene, bounds))
        {
            outError = "Northline model has invalid placement bounds: " + model.resourcePath;
            return false;
        }
        const Vec3 size = bounds.GetSize();
        diagnostics.push_back(model.resourcePath + " source-world extent=" +
            std::to_string(size.x) + "," + std::to_string(size.y) + "," + std::to_string(size.z));

        if (i == 1)
        {
            // The station shell owns the walkable floor, doorway and switch coordinates.
            continue;
        }
        const auto root = model.GetRootEntityRef();
        const auto* transform = registry.TryGet<SceneECS::LocalTransform>(root.entity);
        if (transform == nullptr)
        {
            outError = "Northline model root lost its local transform: " + model.resourcePath;
            return false;
        }
        auto& authored = placements[i];
        authored = *transform;
        if (i == 0)
        {
            // The calibrated 6.233 m source spans 4.30 m after scaling.
            authored.scale *= RVX_PORSCHE_SCALE;
            authored.translation.y -= RVX_PORSCHE_SOURCE_FLOOR * RVX_PORSCHE_SCALE;
        }
        else
        {
            const Vec3 contact(bounds.GetCenter().x, bounds.GetMin().y, bounds.GetCenter().z);
            authored.translation += StationProps[i - 2].floorCenter - contact;
        }
    }

    for (size_t i = 0; i < m_models.size(); ++i)
    {
        if (i != 1 && !context.scene.SetLocalTransform(
                          m_models[i].GetRootEntityRef().entity, placements[i]))
        {
            outError = "Could not place a Northline model: " + m_models[i].resourcePath;
            return false;
        }
    }
    m_boundsDiagnostics = std::move(diagnostics);
    return true;
}

void RoadsideStationSample::Update(SampleContext& context, float deltaTime)
{
    if (!m_error.empty())
        return;

    const auto environment = context.environments.UpdateReadiness(m_environment);
    if (environment.IsTerminal())
    {
        m_error = "Northline environment load failed: " + environment.diagnostic;
        return;
    }
    // Keep the skybox in its own presented revision. The nine authored models
    // prepare concurrently, then acquire identities in placement order.
    if (m_models.empty() && m_environment.IsValid() &&
        !context.models.RequestGroupByAssetId(context.options.modelAssetIds, m_models, m_error))
        return;

    bool modelsReady = !m_models.empty();
    for (auto& model : m_models)
    {
        context.models.PollReadiness(model);
        if (model.status.IsTerminal())
        {
            // A failed group can already have released an earlier peer.
            // Prefer the failing request's own diagnostic over a stale handle.
            m_error = "Northline model load failed for " + model.resourcePath + ": " + model.status.diagnostic;
            if (model.lastReadinessRequest == model.request)
                return;
        }
        modelsReady &= model.IsCPUReady();
    }
    if (!m_error.empty())
        return;
    if (modelsReady && !m_placed)
    {
        m_placed = PlaceReadyModels(context, m_error);
        if (!m_placed)
        {
            for (auto& model : m_models)
                static_cast<void>(context.models.Cancel(model));
            return;
        }
    }

    if (m_walkthrough && m_epochStarted && m_walkthroughTick < EndTick)
    {
        ++m_walkthroughTick;
        if (!ApplyPlayerCommand(context, WalkthroughCommand(deltaTime), deltaTime))
            m_error = "The walkthrough could not apply a camera or light update";
    }
    else if (m_play)
    {
        PlayerCommand command = m_liveCommand;
        m_liveCommand = {};
        command.yawDelta *= TurnSpeed * deltaTime;
        command.pitchDelta *= TurnSpeed * deltaTime;
        if (!ApplyPlayerCommand(context, command, deltaTime))
            m_error = "The station could not apply a camera or light update";
    }
}

SampleReadiness RoadsideStationSample::GetReadiness(const SampleRenderDiagnostics& diagnostics) const
{
    if (!m_error.empty())
        return SampleReadiness::Failed(m_error);
    if (!m_placed || !m_environment.IsValid())
        return SampleReadiness::Pending("Waiting for the Northline models and environment");
    if (!std::ranges::all_of(m_models, &LoadedSampleModel::IsFullyResident))
        return SampleReadiness::Pending("Waiting for cooked Northline materials");
    if (!HasSampleRenderQualityPresentedScene(diagnostics, 2) ||
        !IsSampleRenderPathExecutionQualified(m_renderPath, diagnostics))
    {
        return SampleReadiness::Pending("Waiting for presented Northline raster evidence");
    }
    return SampleReadiness::Ready();
}

bool RoadsideStationSample::ValidateResult(const SampleRenderDiagnostics& diagnostics, std::string& outError) const
{
    const auto readiness = GetReadiness(diagnostics);
    outError = readiness.reason;
    if (!readiness.IsReady())
        return false;
    if (!m_walkthrough)
        return true;

    const bool stationReached = m_enteredOffice && m_enteredBay && m_switchReached;
    const uint32 expectedToggles = m_walkthroughTick < SwitchOnTick ? 0u :
        (m_walkthroughTick < SwitchOffTick ? 1u : 2u);
    const bool expectedPower = expectedToggles == 1;
    if (!m_epochStarted || m_walkthroughTick < 360 || !stationReached ||
        m_toggleCount != expectedToggles || m_lightsEnabled != expectedPower ||
        (m_totalCandela > 0.0f) != expectedPower ||
        (m_walkthroughTick < DepartTick && !NearSwitch(m_position)) ||
        (m_walkthroughTick == EndTick &&
         (!m_returnedToForecourt || glm::length(m_position - ForecourtSpawn) > 0.02f)))
    {
        outError = "Roadside station replay missed a doorway, switch state, or return checkpoint";
        return false;
    }
    return true;
}

void RoadsideStationSample::AppendReport(SampleFeatureReporter& reporter) const
{
    if (m_placed)
        reporter.Enable("AuthoredRoadsideStationComposition");
    reporter.ResourceDiagnostic("Powered by Poly Haven (CC0 workshop props and environment)");
    reporter.ResourceDiagnostic("roadside.exposure_ev100=" + std::to_string(m_exposureEV100));
    reporter.ResourceDiagnostic("roadside.porsche_scale=" + std::to_string(RVX_PORSCHE_SCALE));
    for (const auto& diagnostic : m_boundsDiagnostics)
        reporter.ResourceDiagnostic(diagnostic);
    if (!m_error.empty())
        reporter.Fallback(m_error);
    if (m_switchReached)
        reporter.Enable("RoadsideStationSwitchReached");
    if (m_returnedToForecourt)
        reporter.Enable("RoadsideStationReturnedToForecourt");
    reporter.Enable(m_lightsEnabled ? "RoadsideStationInspectionLightsOn" :
                                     "RoadsideStationInspectionLightsOff");
    reporter.ResourceDiagnostic("roadside.walkthrough_tick=" + std::to_string(m_walkthroughTick));
    reporter.ResourceDiagnostic("roadside.entered_office=" + std::to_string(m_enteredOffice));
    reporter.ResourceDiagnostic("roadside.entered_bay=" + std::to_string(m_enteredBay));
    reporter.ResourceDiagnostic("roadside.position_x_mm=" + std::to_string(std::lround(m_position.x * 1000.0f)));
    reporter.ResourceDiagnostic("roadside.position_z_mm=" + std::to_string(std::lround(m_position.y * 1000.0f)));
    reporter.ResourceDiagnostic("roadside.inspection_toggle_count=" + std::to_string(m_toggleCount));
    reporter.ResourceDiagnostic("roadside.inspection_total_candela=" + std::to_string(m_totalCandela));
}

void RoadsideStationSample::Shutdown(SampleContext& context)
{
    for (auto& model : m_models)
    {
        static_cast<void>(context.models.Cancel(model));
    }
    static_cast<void>(context.environments.Cancel(m_environment));
    m_models.clear();
    m_inspectionLights = {};
    m_placed = false;
}
}
