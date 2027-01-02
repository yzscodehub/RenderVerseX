#include "Nature/NatureScene.h"

#include "ECS/ProcessorScheduler.h"
#include "Scene/ECS/Fragments.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace RVX::Nature
{
namespace
{
    constexpr float RVX_RIVER_SAMPLE_SPACING = 0.5f;
    constexpr uint32 RVX_MAX_LANDSCAPE_CHUNKS_PER_AXIS = 64;

    [[nodiscard]] bool IsFiniteVec3(const Vec3& value)
    {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    }

    [[nodiscard]] float CenterSlope(std::span<const Vec4> profile, std::size_t index)
    {
        const std::size_t first = index == 0 ? index : index - 1;
        const std::size_t last = std::min(index + 1, profile.size() - 1);
        return (profile[last].x - profile[first].x) / (profile[last].z - profile[first].z);
    }

    [[nodiscard]] RiverRenderPoint InterpolateRiverPoint(const Vec4& first,
                                                         const Vec4& last,
                                                         float firstSlope,
                                                         float lastSlope,
                                                         float t)
    {
        const float squared = t * t;
        const float cubed = squared * t;
        const float distance = last.z - first.z;
        const float center = (2.0f * cubed - 3.0f * squared + 1.0f) * first.x +
                             (cubed - 2.0f * squared + t) * firstSlope * distance +
                             (-2.0f * cubed + 3.0f * squared) * last.x +
                             (cubed - squared) * lastSlope * distance;
        return {
            .position = Vec3(center, std::lerp(first.y, last.y, t),
                             std::lerp(first.z, last.z, t)),
            .halfWidth = std::lerp(first.w, last.w, t)
        };
    }
}

bool BuildRiverCenterline(std::span<const Vec4> profile, std::vector<RiverRenderPoint>& outPoints)
{
    if (profile.size() < 2 || profile.size() > RVX_MAX_RIVER_RENDER_POINTS)
    {
        return false;
    }

    for (std::size_t index = 0; index < profile.size(); ++index)
    {
        const Vec4& point = profile[index];
        if (!IsFiniteVec3(Vec3(point)) || !std::isfinite(point.w) || point.w <= 0.0f ||
            (index != 0 && point.z <= profile[index - 1].z))
        {
            return false;
        }
    }

    try
    {
        std::vector<RiverRenderPoint> points;
        points.reserve(profile.size());
        points.push_back({.position = Vec3(profile.front()), .halfWidth = profile.front().w});
        for (std::size_t index = 0; index + 1 < profile.size(); ++index)
        {
            const Vec4& first = profile[index];
            const Vec4& last = profile[index + 1];
            const double segmentCount = std::ceil(
                (static_cast<double>(last.z) - first.z) / RVX_RIVER_SAMPLE_SPACING);
            if (segmentCount > static_cast<double>(RVX_MAX_RIVER_RENDER_POINTS - points.size()))
            {
                return false;
            }
            const auto segments = static_cast<std::size_t>(segmentCount);
            const float firstSlope = CenterSlope(profile, index);
            const float lastSlope = CenterSlope(profile, index + 1);
            for (std::size_t step = 1; step < segments; ++step)
            {
                const float t = static_cast<float>(step) / static_cast<float>(segments);
                const RiverRenderPoint point =
                    InterpolateRiverPoint(first, last, firstSlope, lastSlope, t);
                if (!IsFiniteVec3(point.position) || point.position.z <= points.back().position.z)
                {
                    return false;
                }
                points.push_back(point);
            }
            if (last.z <= points.back().position.z)
            {
                return false;
            }
            points.push_back({.position = Vec3(last), .halfWidth = last.w});
        }
        outPoints = std::move(points);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

bool BuildLandscapeLods(const AABB& bounds,
                        uint32 chunksPerAxis,
                        const Vec3& cameraPosition,
                        bool cinematic,
                        std::vector<uint8>& outLevels)
{
    if (!bounds.IsValid() || !IsFiniteVec3(bounds.GetMin()) || !IsFiniteVec3(bounds.GetMax()) ||
        !IsFiniteVec3(cameraPosition) || chunksPerAxis == 0 ||
        chunksPerAxis > RVX_MAX_LANDSCAPE_CHUNKS_PER_AXIS)
    {
        return false;
    }

    const Vec3 extent = bounds.GetMax() - bounds.GetMin();
    if (!IsFiniteVec3(extent) || extent.x <= 0.0f || extent.z <= 0.0f)
    {
        return false;
    }

    try
    {
        std::vector<uint8> levels(static_cast<std::size_t>(chunksPerAxis) * chunksPerAxis);
        const float stepX = extent.x / static_cast<float>(chunksPerAxis);
        const float stepZ = extent.z / static_cast<float>(chunksPerAxis);
        const float nearDistance = cinematic ? 76.0f : 44.0f;
        const float middleDistance = cinematic ? 155.0f : 98.0f;
        for (uint32 z = 0; z < chunksPerAxis; ++z)
        {
            for (uint32 x = 0; x < chunksPerAxis; ++x)
            {
                const float minX = bounds.GetMin().x + static_cast<float>(x) * stepX;
                const float minZ = bounds.GetMin().z + static_cast<float>(z) * stepZ;
                const float dx = cameraPosition.x - std::clamp(cameraPosition.x, minX, minX + stepX);
                const float dz = cameraPosition.z - std::clamp(cameraPosition.z, minZ, minZ + stepZ);
                const float distanceSquared = dx * dx + dz * dz;
                uint8 level = 2;
                if (distanceSquared < nearDistance * nearDistance)
                {
                    level = 0;
                }
                else if (distanceSquared < middleDistance * middleDistance)
                {
                    level = 1;
                }
                levels[static_cast<std::size_t>(z) * chunksPerAxis + x] = level;
            }
        }

        // Only the coarsest level can violate the one-level neighbor rule.
        // Promote a coarse neighbor once without changing any fine choices.
        for (uint32 z = 0; z < chunksPerAxis; ++z)
        {
            for (uint32 x = 0; x < chunksPerAxis; ++x)
            {
                const auto index = static_cast<std::size_t>(z) * chunksPerAxis + x;
                if (levels[index] != 0)
                {
                    continue;
                }
                if (x > 0)
                    levels[index - 1] = std::min<uint8>(levels[index - 1], 1);
                if (x + 1 < chunksPerAxis)
                    levels[index + 1] = std::min<uint8>(levels[index + 1], 1);
                if (z > 0)
                    levels[index - chunksPerAxis] = std::min<uint8>(levels[index - chunksPerAxis], 1);
                if (z + 1 < chunksPerAxis)
                    levels[index + chunksPerAxis] = std::min<uint8>(levels[index + chunksPerAxis], 1);
            }
        }
        outLevels = std::move(levels);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

struct NatureScene::Publisher
{
    bool active = true;
    bool published = false;
    bool failed = false;
    LandscapeRenderSnapshotItem landscape;
    VegetationRenderSnapshotItem vegetation;
    RiverRenderSnapshotItem river;
};

NatureScene::~NatureScene()
{
    static_cast<void>(Detach());
}

bool NatureScene::Attach(SceneECS::SceneEcsRuntime& runtime,
                          SceneECS::SceneEntityRef source,
                          const NatureSceneDesc& desc)
{
    if (!runtime.CanAttachNatureFeaturePublisher(source) || m_scope.has_value())
    {
        return false;
    }

    std::shared_ptr<Publisher> publisher;
    try
    {
        publisher = std::make_shared<Publisher>();
    }
    catch (...)
    {
        return false;
    }
    publisher->landscape.seed = desc.seed;
    publisher->landscape.worldBounds = desc.worldBounds;
    publisher->vegetation.seed = desc.seed;
    publisher->vegetation.density = desc.vegetationDensity;
    publisher->vegetation.wind = desc.wind;
    publisher->river.speed = desc.riverSpeed;
    publisher->river.tint = desc.riverTint;
    publisher->river.cinematic = desc.cinematic;
    if (!BuildRiverCenterline(desc.riverProfile, publisher->river.centerline) ||
        !publisher->landscape.IsStructurallyValid() ||
        !publisher->vegetation.IsStructurallyValid() ||
        !publisher->river.IsStructurallyValid())
    {
        return false;
    }

    m_scope = runtime.BeginProcessorRegistrationScope();
    if (!m_scope.has_value())
    {
        return false;
    }

    m_runtime = &runtime;
    m_publisher = publisher;
    try
    {
        if (runtime.RegisterProcessor({
                .name = "NatureScene.Publish." + std::to_string(source.entity.GetPackedValue()),
                .phase = ECS::ProcessorPhase::Feature,
                .stepMode = ECS::ProcessorStepMode::Variable,
                .runWithContext = [&runtime, source, publisher](ECS::ProcessorExecutionContext& context)
                {
                    const auto* lifecycle =
                        context.registry.TryGet<SceneECS::EntityLifecycleState>(source.entity);
                    if (!publisher->active || publisher->published ||
                        lifecycle == nullptr || lifecycle->phase != SceneECS::EntityLifecyclePhase::Alive)
                    {
                        return;
                    }
                    if (publisher->failed)
                    {
                        context.ReportFailure("NatureScene retained an earlier publication failure.");
                        return;
                    }

                    try
                    {
                        publisher->published =
                            runtime.PublishLandscapeFeatureSnapshot(source.entity, publisher->landscape, 1) &&
                            runtime.PublishVegetationFeatureSnapshot(source.entity, publisher->vegetation, 1) &&
                            runtime.PublishRiverFeatureSnapshot(source.entity, publisher->river, 1);
                    }
                    catch (...)
                    {
                        publisher->published = false;
                    }
                    if (!publisher->published)
                    {
                        publisher->failed = true;
                        context.ReportFailure("NatureScene could not publish its cooked feature snapshots.");
                    }
                }
            }) &&
            runtime.CompileProcessors() &&
            runtime.CloseProcessorRegistrationScope(*m_scope))
        {
            return true;
        }
    }
    catch (...)
    {
        // The processor scope is removed on every failed initialization path.
    }
    static_cast<void>(Detach());
    return false;
}

bool NatureScene::Detach() noexcept
{
    if (m_runtime != nullptr && !m_runtime->IsProcessorRegistrationSafe())
    {
        return false;
    }
    if (m_publisher != nullptr)
    {
        m_publisher->active = false;
    }
    if (m_scope.has_value() && !m_runtime->RemoveProcessorRegistrationScope(*m_scope))
    {
        return false;
    }
    m_scope.reset();
    m_publisher.reset();
    m_runtime = nullptr;
    return true;
}

bool NatureScene::HasPublished() const noexcept
{
    return m_publisher != nullptr && m_publisher->published;
}

bool NatureScene::HasFailed() const noexcept
{
    return m_publisher != nullptr && m_publisher->failed;
}
}
