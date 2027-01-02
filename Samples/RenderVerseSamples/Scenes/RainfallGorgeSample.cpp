#include "Scenes/RainfallGorgeSample.h"

#include "Core/Hash/SHA256.h"
#include "Core/MathTypes.h"
#include "Samples/SampleContext.h"
#include "Samples/SampleRenderPathPolicy.h"
#include "Samples/SampleRenderQualityDiagnostics.h"
#include "Scene/ECS/Fragments.h"
#include "Scene/ECS/RenderFragments.h"
#include "Scenes/GorgeLayout.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>

namespace RVX
{
namespace
{
    constexpr uint32 RVX_GORGE_SEED = 3461;
    using Gorge::RVX_GORGE_WALK_SPEED;
    constexpr float RVX_LOD_CAMERA_REFRESH_DISTANCE = 0.5f;
    const AABB GorgeBounds(Vec3(-128.0f, -8.0f, -128.0f), Vec3(128.0f, 100.0f, 128.0f));
    const auto& GorgeRoute = Gorge::RVX_GORGE_WAYPOINTS;

    [[nodiscard]] bool ValidatePackageLayout(const std::filesystem::path& modelPath,
                                             std::string& outError)
    {
        // The host has already admitted this physical evidence path. It is
        // used only to locate the layout sidecar. Resource requests use IDs.
        const auto modelDirectory = modelPath.parent_path();
        const auto cookedDirectory = modelDirectory.parent_path();
        if (modelPath.filename() != "scene.rva" ||
            modelDirectory.filename() != "rainfall-gorge-v1" ||
            cookedDirectory.filename() != "cooked")
        {
            outError = "Rainfall Gorge requires its fixed cooked model package.";
            return false;
        }

        std::error_code error;
        const auto assetRoot = std::filesystem::canonical(cookedDirectory.parent_path(), error);
        if (error)
        {
            outError = "Rainfall Gorge cooked asset root is unavailable.";
            return false;
        }
        const auto layoutPath = assetRoot / "Nature" / "layout.json";
        const auto resolvedPath = std::filesystem::canonical(layoutPath, error);
        if (error || resolvedPath != layoutPath || !std::filesystem::is_regular_file(resolvedPath, error))
        {
            outError = "Rainfall Gorge package is missing its local Nature/layout.json. Restage the cooked package.";
            return false;
        }

        std::vector<char> bytes(Gorge::RVX_GORGE_LAYOUT_BYTE_COUNT);
        std::ifstream layout(resolvedPath, std::ios::binary);
        const auto expectedLength =
            static_cast<std::streamsize>(Gorge::RVX_GORGE_LAYOUT_BYTE_COUNT);
        layout.read(bytes.data(), expectedLength);
        if (layout.gcount() != expectedLength || layout.get() != std::char_traits<char>::eof() ||
            layout.bad())
        {
            outError = "Rainfall Gorge packaged layout size differs from this build. Restage the cooked package.";
            return false;
        }

        Hash::SHA256Hasher hasher;
        hasher.Update(bytes.data(), bytes.size());
        if (hasher.FinalizeHex() != Gorge::RVX_GORGE_LAYOUT_SHA256)
        {
            outError = "Rainfall Gorge packaged layout SHA-256 differs from this build. Restage the cooked package.";
            return false;
        }
        return true;
    }

    [[nodiscard]] Quat LookRotation(const Vec3& position, const Vec3& target)
    {
        return glm::normalize(glm::quat_cast(
            glm::inverse(glm::lookAt(position, target, Vec3(0.0f, 1.0f, 0.0f)))));
    }

    [[nodiscard]] Vec3 GorgeRouteSlope(std::size_t index)
    {
        const std::size_t first = index == 0 ? index : index - 1;
        const std::size_t last = std::min(index + 1, GorgeRoute.size() - 1);
        return (GorgeRoute[last] - GorgeRoute[first]) /
               (GorgeRoute[last].z - GorgeRoute[first].z);
    }

    [[nodiscard]] Vec3 SampleRoute(float z)
    {
        if (z <= GorgeRoute.back().z)
        {
            return GorgeRoute.back();
        }
        for (std::size_t index = 0; index + 1 < GorgeRoute.size(); ++index)
        {
            const Vec3& first = GorgeRoute[index];
            const Vec3& last = GorgeRoute[index + 1];
            if (z < last.z)
            {
                continue;
            }
            const float distance = last.z - first.z;
            const float t = std::clamp((z - first.z) / distance, 0.0f, 1.0f);
            const float squared = t * t;
            const float cubed = squared * t;
            const Vec3 point = (2.0f * cubed - 3.0f * squared + 1.0f) * first +
                               (cubed - 2.0f * squared + t) * distance * GorgeRouteSlope(index) +
                               (-2.0f * cubed + 3.0f * squared) * last +
                               (cubed - squared) * distance * GorgeRouteSlope(index + 1);
            return Vec3(point.x, point.y, z);
        }
        return GorgeRoute.front();
    }

    [[nodiscard]] Vec3 UpstreamTarget(const Vec3& position)
    {
        const float z = std::max(position.z - 16.0f, Gorge::RVX_GORGE_PROFILE.front().z);
        for (std::size_t index = 0; index + 1 < Gorge::RVX_GORGE_PROFILE.size(); ++index)
        {
            const Vec4& first = Gorge::RVX_GORGE_PROFILE[index];
            const Vec4& last = Gorge::RVX_GORGE_PROFILE[index + 1];
            if (z <= last.z)
            {
                const float t = std::clamp((z - first.z) / (last.z - first.z), 0.0f, 1.0f);
                return Vec3(std::lerp(first.x, last.x, t), std::lerp(first.y, last.y, t) + 1.0f, z);
            }
        }
        const Vec4& last = Gorge::RVX_GORGE_PROFILE.back();
        return Vec3(last.x, last.y + 1.0f, last.z);
    }

    [[nodiscard]] Vec3 GorgeLookTarget(const Vec3& position)
    {
        const Vec3 upstream = UpstreamTarget(position);
        // Rise over the last bend and turn back into the valley. Interpolate
        // heading and pitch separately so opposing sight lines never cancel.
        const float turn = glm::smoothstep(60.0f, 103.0f, -position.z);
        if (turn == 0.0f)
        {
            return upstream;
        }
        const Vec3 forward = upstream - position;
        const Vec3 downstream = Vec3(-6.0f, 4.6f, -68.0f) - position;
        const float heading = std::lerp(std::atan2(forward.x, -forward.z),
                                        std::atan2(downstream.x, -downstream.z), turn);
        const float slope = std::lerp(forward.y / std::hypot(forward.x, forward.z),
                                      downstream.y / std::hypot(downstream.x, downstream.z), turn);
        return position + Vec3(std::sin(heading), slope, -std::cos(heading));
    }
}

const SampleInfo& RainfallGorgeSample::GetInfo() const noexcept
{
    static const SampleInfo info = []
    {
        SampleInfo value{
            "rainfall-gorge", "Rainfall Gorge",
            "A rain-soaked canyon with a flowing stream, swaying vegetation, and a continuous bank-side route",
            "rainfall-gorge-v1", SampleAssetPolicy::Fixed,
            "rainfall-gorge-environment-v1", SampleEnvironmentPolicy::Required,
            true, SampleRenderPath::Direct};
        value.requiredCookedAssetIds = {value.defaultAssetId, value.defaultEnvironmentId};
        value.requiresPerObjectBindings = true;
        return value;
    }();
    return info;
}

SampleWorldRequirements RainfallGorgeSample::GetWorldRequirements() const
{
    return MakeRenderShowcaseWorldRequirements();
}

bool RainfallGorgeSample::Setup(SampleContext& context, std::string& outError)
{
    m_error.clear();
    m_tour = context.options.viewBookmarkId == "walkthrough" || context.options.showcaseTour;
    m_cinematic = context.options.showcaseProfile == SampleShowcaseProfile::Cinematic;
    m_epochStarted = false;
    m_routeSeconds = 0.0;
    m_lodChangeCount = 0;
    m_terrainChunks.fill(ECS::EntityHandle::Invalid());
    m_activeLodLevels.clear();
    m_terrainReady = false;
    m_natureAttached = false;
    if (!ValidatePackageLayout(context.options.modelPath, outError))
    {
        return false;
    }
    if (context.options.renderPath == SampleRenderPath::GPUDriven)
    {
        outError = "Rainfall Gorge requires Direct submission for authored wind and motion vectors.";
        return false;
    }
    m_renderPath = SampleRenderPath::Direct;
    if (!ApplySampleRenderPathPolicy(m_renderPath, context.renderSettings.gpuCulling, outError))
    {
        return false;
    }
    context.renderSettings.instancingMode = RenderInstancingMode::Disabled;

    const SampleInfo& info = GetInfo();
    if (!context.models.RequestByAssetId(info.defaultAssetId, m_model, outError))
    {
        return false;
    }
    SampleEnvironmentLoadOptions environment;
    environment.quality = context.options.quality;
    environment.smoke = context.options.smoke;
    if (!context.environments.RequestByAssetId(info.defaultEnvironmentId, environment,
                                               m_environment, outError))
    {
        Shutdown(context);
        return false;
    }

    SceneECS::RuntimeEntityDesc sun;
    const Vec3 sunlight = -glm::normalize(Gorge::RVX_GORGE_SUN);
    sun.localTransform.rotation = LookRotation(Vec3(0.0f), sunlight);
    const SceneECS::Light directional{
        .type = SceneECS::LightType::Directional,
        .color = Gorge::RVX_GORGE_SUN_COLOR,
        .intensity = Gorge::RVX_GORGE_SUN_INTENSITY,
        .intensityUnit = SceneECS::LightIntensityUnit::Lux,
        .shadowBias = 0.001f,
        .castsShadows = true
    };
    if (!context.sceneLifetime.CreateAndAdoptWithFragments(
            sun, directional, SceneECS::Visibility{}).IsValid() ||
        (m_tour && !UpdateCamera(context)))
    {
        outError = "Rainfall Gorge could not create its directional light or tour camera.";
        Shutdown(context);
        return false;
    }

    auto& shadows = context.renderSettings.shadows;
    shadows.enabled = true;
    shadows.atlasResolution = m_cinematic ? 4096u : 2048u;
    shadows.cascadeCount = 3;
    shadows.maxDistance = m_cinematic ? 142.0f : 90.0f;
    shadows.shadowBias = 0.001f;
    shadows.softContactHardening = m_cinematic;
    shadows.specularAntialiasing = m_cinematic;

    auto& post = context.renderSettings.postProcess;
    post.enabled = true;
    post.enableVelocityOutput = true;
    post.antiAliasingMode = RenderAntiAliasingMode::TAA;
    post.ambientOcclusion.enabled = true;
    post.enableSSR = m_cinematic;
    post.enableBloom = true;
    post.bloomThreshold = 2.6f;
    post.bloomIntensity = 0.12f;
    post.toneMappingOperator = RenderToneMappingOperator::ACES;
    post.exposureSettings.mode = RenderExposureMode::ManualEV100;
    post.exposureSettings.manualEV100 = 1.15f;

    context.renderSettings.wind = {.direction = Vec2(Gorge::RVX_GORGE_WIND.x, Gorge::RVX_GORGE_WIND.z),
                                   .strength =
                                       std::min(1.0f, std::hypot(Gorge::RVX_GORGE_WIND.x, Gorge::RVX_GORGE_WIND.z))};

    auto& fog = context.renderSettings.volumetricLighting;
    fog.enabled = true;
    fog.enableTemporalReprojection = true;
    fog.enableDirectionalShadowing = true;
    fog.enableLocalShadowing = false;
    fog.density = m_cinematic ? 0.0034f : 0.0026f;
    fog.anisotropy = 0.30f;
    fog.maxDistanceMeters = 130.0f;
    fog.heightFogBaseMeters = 1.3f;
    fog.heightFogFalloffPerMeter = 0.085f;
    return true;
}

bool RainfallGorgeSample::ResolveTerrainChunks(SampleContext& context)
{
    const auto& meshIds = m_model.status.modelMetadata.meshAssetIds;
    if (meshIds.size() < 3 * RVX_CHUNK_COUNT ||
        !std::all_of(meshIds.begin(), meshIds.begin() + 3 * RVX_CHUNK_COUNT,
                     [](AssetId id) { return id.IsValid(); }))
    {
        return false;
    }
    const auto finestEnd = meshIds.begin() + RVX_CHUNK_COUNT;
    for (const auto member : m_model.status.members)
    {
        const auto* mesh = context.scene.GetRegistry().TryGet<SceneECS::Mesh>(member);
        if (mesh == nullptr)
        {
            continue;
        }
        const auto found = std::find(meshIds.begin(), finestEnd, mesh->meshAssetId);
        if (found == finestEnd)
        {
            continue;
        }
        auto& entity = m_terrainChunks[static_cast<std::size_t>(found - meshIds.begin())];
        if (entity.IsValid() || mesh->submeshCount != 1)
        {
            return false;
        }
        entity = member;
    }
    return std::all_of(m_terrainChunks.begin(), m_terrainChunks.end(),
                       [](ECS::EntityHandle entity) { return entity.IsValid(); });
}

bool RainfallGorgeSample::SelectTerrainLods(SampleContext& context, const Vec3& cameraPosition)
{
    const Vec3 delta = cameraPosition - m_lastLodCamera;
    if (!m_activeLodLevels.empty() &&
        glm::dot(delta, delta) < RVX_LOD_CAMERA_REFRESH_DISTANCE * RVX_LOD_CAMERA_REFRESH_DISTANCE)
    {
        return true;
    }
    std::vector<uint8> levels;
    if (!Nature::BuildLandscapeLods(GorgeBounds, RVX_CHUNKS_PER_AXIS,
                                    cameraPosition, m_cinematic, levels))
    {
        return false;
    }
    const auto& meshIds = m_model.status.modelMetadata.meshAssetIds;
    for (std::size_t index = 0; index < levels.size(); ++index)
    {
        const uint8 previous = m_activeLodLevels.empty() ? 0 : m_activeLodLevels[index];
        if (previous == levels[index])
        {
            continue;
        }
        const ECS::EntityHandle entity = m_terrainChunks[index];
        const auto* mesh = context.scene.GetRegistry().TryGet<SceneECS::Mesh>(entity);
        if (mesh == nullptr)
        {
            return false;
        }
        auto replacement = *mesh;
        replacement.meshAssetId = meshIds[static_cast<std::size_t>(levels[index]) * RVX_CHUNK_COUNT + index];
        // Every level uses the same chunk transform, material, and retained
        // source bounds. Only the independently resident mesh ID changes.
        if (!context.scene.SetFragment(entity, replacement))
        {
            return false;
        }
        ++m_lodChangeCount;
    }
    m_lastLodCamera = cameraPosition;
    m_activeLodLevels = std::move(levels);
    return true;
}

bool RainfallGorgeSample::StartNature(SampleContext& context)
{
    const SceneECS::SceneEntityRef source =
        context.sceneLifetime.CreateAndAdoptWithFragments({}, SceneECS::NatureRuntimeTag{});
    if (!source.IsValid())
    {
        return false;
    }
    const Nature::NatureSceneDesc desc{
        .seed = RVX_GORGE_SEED,
        .worldBounds = GorgeBounds,
        .riverProfile = Gorge::RVX_GORGE_PROFILE,
        .vegetationDensity = 1.0f,
        .wind = Gorge::RVX_GORGE_WIND,
        .riverSpeed = Gorge::RVX_GORGE_RIVER_SPEED,
        .riverTint = Gorge::RVX_GORGE_RIVER_TINT,
        .cinematic = m_cinematic
    };
    return m_nature.Attach(context.scene, source, desc);
}

bool RainfallGorgeSample::UpdateCamera(SampleContext& context)
{
    const float z = std::max(GorgeRoute.front().z -
                                 static_cast<float>(m_routeSeconds) * RVX_GORGE_WALK_SPEED,
                             GorgeRoute.back().z);
    const Vec3 position = SampleRoute(z);
    const Vec3 target = GorgeLookTarget(position);
    return context.cameras.SetPose(context.camera,
        {.position = position, .rotation = LookRotation(position, target)});
}

void RainfallGorgeSample::Update(SampleContext& context, float deltaTime)
{
    if (!m_error.empty())
    {
        return;
    }
    const auto model = context.models.UpdateReadiness(m_model);
    const auto sky = context.environments.UpdateReadiness(m_environment);
    if (model.IsTerminal() || sky.IsTerminal())
    {
        m_error = "Rainfall Gorge cooked load failed: " + (model.IsTerminal() ? model.diagnostic : sky.diagnostic);
        return;
    }
    if (m_tour && m_epochStarted && std::isfinite(deltaTime) && deltaTime > 0.0f)
    {
        const double routeDuration = (GorgeRoute.front().z - GorgeRoute.back().z) / RVX_GORGE_WALK_SPEED;
        m_routeSeconds = std::min(m_routeSeconds + deltaTime, routeDuration);
        if (!UpdateCamera(context))
        {
            m_error = "Rainfall Gorge could not move its tour camera.";
            return;
        }
    }
    if (!m_model.IsFullyResident() || !m_environment.IsValid())
    {
        return;
    }
    if (!m_terrainReady)
    {
        m_terrainReady = ResolveTerrainChunks(context);
        if (!m_terrainReady)
        {
            m_error = "Rainfall Gorge terrain does not match its cooked LOD chunk inventory.";
            return;
        }
    }
    const auto* camera = context.scene.GetRegistry().TryGet<SceneECS::LocalTransform>(context.camera.entity);
    if (camera == nullptr || !SelectTerrainLods(context, camera->translation))
    {
        m_error = "Rainfall Gorge could not select its resident terrain LODs.";
        return;
    }
    if (!m_natureAttached)
    {
        // Initial LOD writes occur before the River packet can enter the
        // same freeze. A presented River proves the resulting scene reached
        // the renderer after the first LOD selection.
        m_natureAttached = StartNature(context);
        if (!m_natureAttached)
        {
            m_error = "Rainfall Gorge could not register its Nature producer.";
        }
    }
    if (m_nature.HasFailed())
    {
        m_error = "Rainfall Gorge could not publish Landscape, Vegetation, and River.";
    }
}

bool RainfallGorgeSample::ControlsCameraPose() const noexcept
{
    return m_tour;
}

bool RainfallGorgeSample::BeginDeterministicEpoch(SampleContext& context, std::string& outError)
{
    if (!m_tour)
    {
        return true;
    }
    m_routeSeconds = 0.0;
    if (!UpdateCamera(context) || !context.cameras.MarkCut(context.camera))
    {
        outError = "Rainfall Gorge could not reset its tour camera.";
        return false;
    }
    m_epochStarted = true;
    return true;
}

SampleReadiness RainfallGorgeSample::GetReadiness(const SampleRenderDiagnostics& diagnostics) const
{
    if (!m_error.empty() || m_nature.HasFailed())
    {
        return SampleReadiness::Failed(m_error.empty()
            ? "Rainfall Gorge Nature publication failed." : m_error);
    }
    if (!m_model.IsFullyResident() || !m_environment.IsValid() || !m_nature.HasPublished())
    {
        return SampleReadiness::Pending("Waiting for Rainfall Gorge cooked resources and Nature.");
    }
    if (!HasSampleRenderQualityPresentedScene(diagnostics, 1) ||
        !HasSampleRenderQualityDirectionalShadowExecution(diagnostics) ||
        !HasSamplePresentedRiver(diagnostics) ||
        !IsSampleShowcaseSubmissionReady(m_renderPath, diagnostics))
    {
        return SampleReadiness::Pending("Waiting for a presented Rainfall Gorge frame with river and shadows.");
    }
    return SampleReadiness::Ready();
}

bool RainfallGorgeSample::ValidateResult(const SampleRenderDiagnostics& diagnostics,
                                        std::string& outError) const
{
    const SampleReadiness readiness = GetReadiness(diagnostics);
    outError = readiness.reason;
    return readiness.IsReady();
}

void RainfallGorgeSample::AppendReport(SampleFeatureReporter& reporter) const
{
    if (m_model.IsFullyResident() && m_environment.IsValid())
    {
        reporter.Enable("RainfallGorgeFullyResident");
    }
    if (m_nature.HasPublished())
    {
        reporter.ResourceDiagnostic("Gorge Landscape, Vegetation, and River were published for extraction.");
    }
    if (!m_activeLodLevels.empty())
    {
        reporter.ResourceDiagnostic("Gorge terrain chunks=" + std::to_string(m_activeLodLevels.size()) +
                                    ", mesh LOD switches=" + std::to_string(m_lodChangeCount));
    }
    if (m_tour)
    {
        reporter.ResourceDiagnostic("Gorge tour elapsed seconds=" + std::to_string(m_routeSeconds));
    }
    if (!m_error.empty())
    {
        reporter.Fallback(m_error);
    }
}

void RainfallGorgeSample::Shutdown(SampleContext& context)
{
    if (!m_nature.Detach() && m_error.empty())
    {
        m_error = "Rainfall Gorge could not unregister its inactive Nature producer.";
    }
    static_cast<void>(context.models.Cancel(m_model));
    static_cast<void>(context.environments.Cancel(m_environment));
    m_natureAttached = false;
}
}
