#pragma once

#include "ResourceSceneAdapters/ECS/EcsEnvironmentLoadCoordinator.h"
#include "Samples/SampleContext.h"
#include "Samples/SampleEnvironmentLoader.h"
#include "Scene/ECS/Fragments.h"
#include "Scene/ECS/RenderFragments.h"
#include "Scene/ECS/SceneEcsRuntime.h"

#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <locale>
#include <optional>
#include <sstream>

namespace RVX::RoomBox
{
    inline std::optional<bool> Enabled()
    {
        char value[2]{};
        size_t size = 0;
        if (getenv_s(&size, value, sizeof(value), "RVX_ROOM_BOX") != 0 || size != 2 ||
            (value[0] != '0' && value[0] != '1'))
            return std::nullopt;
        return value[0] == '1';
    }

    // Called once, on the scene owner thread at the room's GI readiness transition.
    inline bool Install(SampleContext& context, const LoadedSampleEnvironment& environment)
    {
        const auto enabled = Enabled();
        const auto skybox = environment.status.skyboxEntity;
        if (!enabled.has_value() || !environment.IsValid() || !skybox.IsValid() ||
            environment.status.sceneRuntimeId != context.scene.GetSceneRuntimeId())
            return false;
        const auto& registry = context.scene.GetRegistry();
        const auto* published = registry.TryGet<ResourceSceneAdapters::EnvironmentInstanceFragment>(skybox);
        if (!published || !published->prefilteredEnvironmentAssetId.IsValid())
            return false;
        // Entity creation can invalidate borrowed ECS fragment pointers.
        const AssetId cubemap = published->prefilteredEnvironmentAssetId;
        std::ostringstream line;
        line.imbue(std::locale::classic());
        line << std::boolalpha << std::setprecision(9)
             << R"(RVX_ROOM_BOX {"enabled":)" << *enabled
             << R"(,"skybox":)" << skybox.GetPackedValue()
             << R"(,"prefilteredEnvironmentAssetId":)" << cubemap.value;
        if (*enabled)
        {
            SceneECS::RuntimeEntityDesc desc;
            desc.localTransform.translation = Vec3(3.8125f, 0.625f, -1.875f);
            SceneECS::ReflectionProbe box{
                .shape = SceneECS::ReflectionProbeShape::Box,
                .assetSource = SceneECS::ReflectionProbeAssetSource::Custom,
                .customCubemapAssetId = cubemap,
                .influenceExtent = Vec3(1.5f, 1.25f, 1.125f),
                .blendDistance = 0.375f,
                .boxProjectionSize = Vec3(3.0f, 2.5f, 2.25f),
                .boxProjectionOffset = Vec3(0.0f),
                .priority = 100,
                .nearClip = 0.1f,
                .farClip = 100.0f,
                .useBoxProjection = true,
                .useHDR = true,
                .hasValidData = true,
            };
            const auto probe = context.sceneLifetime.CreateAndAdoptWithFragments(
                desc, box, SceneECS::Visibility{.visible = true, .castsShadow = false});
            if (!probe.IsValid() || probe.sceneRuntimeId != environment.status.sceneRuntimeId ||
                probe.entity == skybox || context.scene.GetTransformHierarchy().GetParent(probe.entity).IsValid())
                return false;
            const auto* pose = registry.TryGet<SceneECS::LocalTransform>(probe.entity);
            const auto* applied = registry.TryGet<SceneECS::ReflectionProbe>(probe.entity);
            const auto* visibility = registry.TryGet<SceneECS::Visibility>(probe.entity);
            if (!pose || !applied || !visibility || !visibility->visible || visibility->castsShadow ||
                !registry.IsFragmentEnabled<SceneECS::ReflectionProbe>(probe.entity) ||
                pose->translation != desc.localTransform.translation || pose->rotation != desc.localTransform.rotation ||
                pose->scale != desc.localTransform.scale || applied->shape != box.shape ||
                applied->assetSource != box.assetSource || applied->customCubemapAssetId != cubemap)
                return false;

            const auto vector = [&line](const Vec3& v) { line << '[' << v.x << ',' << v.y << ',' << v.z << ']'; };
            line << R"(,"entity":)" << probe.entity.GetPackedValue()
                 << R"(,"shape":"Box","assetSource":"Custom","customCubemapAssetId":)" << applied->customCubemapAssetId.value
                 << R"(,"center":)";
            vector(pose->translation);
            line << R"(,"extent":)";
            vector(applied->influenceExtent);
            line << R"(,"blendDistance":)" << applied->blendDistance << R"(,"boxProjectionSize":)";
            vector(applied->boxProjectionSize);
            line << R"(,"boxProjectionOffset":)";
            vector(applied->boxProjectionOffset);
            line << R"(,"priority":)" << applied->priority
                 << R"(,"nearClip":)" << applied->nearClip << R"(,"farClip":)" << applied->farClip
                 << R"(,"useBoxProjection":)" << applied->useBoxProjection
                 << R"(,"useHDR":)" << applied->useHDR << R"(,"hasValidData":)" << applied->hasValidData;
        }
        else
            line << R"(,"entity":0)";
        line << "}\n";
        std::cout << line.str() << std::flush;
        return std::cout.good();
    }
}
