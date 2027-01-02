#pragma once

/**
 * @file MarkerModule.h
 * @brief The smallest complete module. The engine must run it without knowing it.
 */

#include "ECS/Query.h"
#include "ModuleApi/IModule.h"
#include "ModuleApi/RuntimeObjectTable.h"
#include "Scene/ECS/SceneEcsRuntime.h"

#include <utility>
#include <vector>

namespace RVX::Test
{
    struct Marker
    {
        static constexpr bool needsModule = true;
        float32 speed = 1.0f;
        Vec4 color{1.0f};
    };

    /** @brief What the renderer gets for a marker. */
    struct MarkerBox
    {
        Mat4 world{1.0f};
        Vec4 color{1.0f};
    };

    /** @brief The service of the module. */
    class IMarkerCounter
    {
    public:
        virtual ~IMarkerCounter() = default;
        [[nodiscard]] virtual uint32 GetMarkerCount() const = 0;
    };

    class MarkerModule final : public IModule, public IMarkerCounter
    {
    public:
        /** Set to false to act like a GPU that still reads the objects. */
        bool canFree = true;
        uint32 createdCount = 0;
        uint32 freedCount = 0;
        uint32 fixedStepCount = 0;

        /** @param draw Creates the passes that draw the boxes, nothing if there is no renderer. */
        explicit MarkerModule(RenderFeatureFactory draw = {}) : m_draw(std::move(draw)) {}

        ModuleInfo GetInfo() const override { return {.name = "Marker"}; }
        void Register(ModuleRegistry& registry) override
        {
            registry.Own<Marker>();
            registry.Provide<IMarkerCounter>(*this);
            if (m_draw)
            {
                registry.AddRenderFeature(m_draw);
            }
        }
        std::unique_ptr<IWorldModule> CreateWorldModule(const WorldModuleContext& world) override
        {
            return std::make_unique<WorldPart>(*this, world.scene);
        }
        uint32 GetMarkerCount() const override { return createdCount - freedCount; }

    private:
        struct Object
        {
            float32 distance = 0.0f;
        };

        class WorldPart final : public IWorldModule
        {
        public:
            WorldPart(MarkerModule& owner, SceneECS::SceneEcsRuntime& scene)
                : m_owner(owner),
                  m_scene(scene),
                  m_objects(
                      [&owner](Object&)
                      {
                          owner.freedCount += owner.canFree ? 1 : 0;
                          return owner.canFree;
                      })
            {
            }

            void RegisterProcessors(ProcessorRegistrar& processors) override
            {
                processors.Add({
                    .name = "Count",
                    .phase = ECS::ProcessorPhase::FixedSimulation,
                    .stepMode = ECS::ProcessorStepMode::Fixed,
                    .run = [this](ECS::Registry&) { ++m_owner.fixedStepCount; },
                });
                processors.Add({
                    .name = "Synchronize",
                    .phase = ECS::ProcessorPhase::Feature,
                    .run = [this](ECS::Registry& registry) { Synchronize(registry); },
                });
            }
            void Release(std::span<const ECS::EntityHandle> entities, ReleaseReceipt& receipt) override
            {
                m_objects.Release(entities, receipt);
            }

        private:
            void Synchronize(ECS::Registry& registry)
            {
                std::vector<std::pair<ECS::EntityHandle, Marker>> markers;
                registry.Query<ECS::Read<Marker>>().Each([&markers](ECS::EntityHandle entity, const Marker& marker)
                                                         { markers.emplace_back(entity, marker); });
                m_objects.Synchronize<Marker>(
                    markers,
                    [this](ECS::EntityHandle, const Marker&)
                    {
                        ++m_owner.createdCount;
                        return std::optional(Object{});
                    },
                    [](ECS::EntityHandle, const Marker& marker, Object& object) { object.distance += marker.speed; });
                for (const auto& [entity, marker] : markers)
                {
                    const uint64 revision = registry.GetFragmentWriteVersion<Marker>(entity) +
                        registry.GetFragmentWriteVersion<SceneECS::RenderWorldTransform>(entity);
                    m_scene.GetRenderChannels().Publish<MarkerBox>(
                        entity, revision,
                        [&]
                        {
                            return MarkerBox{registry.TryGet<SceneECS::RenderWorldTransform>(entity)->matrix,
                                             marker.color};
                        });
                }
            }

            MarkerModule& m_owner;
            SceneECS::SceneEcsRuntime& m_scene;
            RuntimeObjectTable<Object> m_objects;
        };

        RenderFeatureFactory m_draw;
    };
} // namespace RVX::Test
