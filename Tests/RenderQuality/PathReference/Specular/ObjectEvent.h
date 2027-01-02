#pragma once

#include "Samples/SampleModelLoader.h"
#include "Samples/SampleRenderQualityDiagnostics.h"
#include "Scene/ECS/Fragments.h"
#include "Scene/ECS/RenderFragments.h"

#include <array>
#include <iomanip>
#include <iostream>
#include <locale>
#include <sstream>

namespace RVX::CoatEvent
{
    // Single-scenario private replay. Configured on the owner thread before
    // setup. The sample epoch starts after loading and its warmup presentations.
    inline bool objectEnabled = false;
    inline bool resetCapture = false;
    inline uint32 objectTick = 0;
    inline bool objectEpoch = false;

    bool CaptureEvidence(const SampleRenderDiagnostics& d, uint64 frame);

    inline bool MoveTable(const LoadedSampleModel& model, SceneECS::SceneEcsRuntime& scene)
    {
        // 56 and 57 share the TableWood material but belong to the wall.
        constexpr std::array names{"58_Glass", "59_BottleCap", "60_Glass", "61_Glass",
                                   "62_TableWood", "63_TableWood", "64_TableWood"};
        const auto& status = model.status;
        if (!model.IsFullyResident() || status.sceneRuntimeId != scene.GetSceneRuntimeId() ||
            status.modelMetadata.meshAssetIds.size() != 65 || !status.rootEntity.IsValid())
            return false;
        const auto& registry = scene.GetRegistry();
        std::array<ECS::EntityHandle, names.size()> entities{};
        std::array<SceneECS::LocalTransform, names.size()> before{};
        for (size_t i = 0; i < names.size(); ++i)
        {
            const auto entity = status.FindUniqueEntityByExactSourceName(names[i]);
            if (!entity || scene.GetTransformHierarchy().GetParent(*entity) != status.rootEntity)
                return false;
            const auto* mesh = registry.TryGet<SceneECS::Mesh>(*entity);
            const auto* local = registry.TryGet<SceneECS::LocalTransform>(*entity);
            if (!local || !mesh || !registry.IsFragmentEnabled<SceneECS::Mesh>(*entity) ||
                mesh->meshAssetId != status.modelMetadata.meshAssetIds[58 + i] || mesh->submeshCount != 1)
                return false;
            entities[i] = *entity;
            before[i] = *local;
        }
        const Vec3 delta(0.0f, 0.0f, 0.8f);
        std::ostringstream line;
        line.imbue(std::locale::classic());
        line << std::setprecision(9) << R"(RVX_COAT_OBJECT {"tick":118,"delta":[0,0,0.8],"entities":[)";
        for (size_t i = 0; i < names.size(); ++i)
        {
            auto next = before[i];
            next.translation += delta;
            if (!scene.SetLocalTransform(entities[i], next)) return false;
            const auto* current = registry.TryGet<SceneECS::LocalTransform>(entities[i]);
            if (!current || current->translation != next.translation || current->rotation != next.rotation ||
                current->scale != next.scale || current->revision != before[i].revision + 1)
                return false;
            const auto& a = before[i].translation;
            const auto& b = current->translation;
            if (i) line << ',';
            line << R"({"mesh":)" << 58+i << R"(,"entity":)" << entities[i].GetPackedValue()
                 << R"(,"before":[)" << a.x << ',' << a.y << ',' << a.z
                 << R"(],"after":[)" << b.x << ',' << b.y << ',' << b.z
                 << R"(],"revisionBefore":)" << before[i].revision
                 << R"(,"revisionAfter":)" << current->revision << '}';
        }
        line << "]}\n";
        std::cout << line.str() << std::flush;
        return true;
    }
}
