#include "Water/WaterModule.h"

#include "WaterRenderFeature.h"

#include "Core/Log.h"
#include "ECS/Query.h"
#include "Scene/ECS/SceneEcsRuntime.h"

namespace RVX::Water
{
namespace
{
    class WaterWorldModule final : public IWorldModule
    {
    public:
        explicit WaterWorldModule(SceneECS::SceneEcsRuntime& scene) : m_scene(scene) {}

        void RegisterProcessors(ProcessorRegistrar& processors) override
        {
            processors.Add({
                .name = "Publish",
                .phase = ECS::ProcessorPhase::Feature,
                .access = {.reads = {typeid(WaterSurface), typeid(SceneECS::RenderWorldTransform),
                                     typeid(SceneECS::Active)}},
                .run = [this](ECS::Registry& registry) { Publish(registry); },
            });
        }

        void Release(std::span<const ECS::EntityHandle> entities, ReleaseReceipt& receipt) override
        {
            // The values that were published belong to the frames that show them.
            for (const ECS::EntityHandle entity : entities)
            {
                receipt.Confirm(entity);
            }
        }

    private:
        void Publish(ECS::Registry& registry)
        {
            registry
                .Query<ECS::Read<WaterSurface>, ECS::Read<SceneECS::RenderWorldTransform>,
                       ECS::Read<SceneECS::Active>>()
                .Each(
                    [&](ECS::EntityHandle entity, const WaterSurface& surface,
                        const SceneECS::RenderWorldTransform& transform, const SceneECS::Active& active)
                    {
                        if (!active.value)
                        {
                            return;
                        }
                        const uint64 revision = registry.GetFragmentWriteVersion<WaterSurface>(entity) +
                            registry.GetFragmentWriteVersion<SceneECS::RenderWorldTransform>(entity);
                        m_scene.GetRenderChannels().Publish<WaterRenderItem>(
                            entity, revision, [&] { return MakeItem(entity, surface, transform); });
                    });
        }

        [[nodiscard]] static WaterRenderItem MakeItem(ECS::EntityHandle entity, const WaterSurface& surface,
                                                      const SceneECS::RenderWorldTransform& transform)
        {
            WaterRenderItem item{.position = Vec3(transform.matrix[3]), .surface = surface};
            if (const std::string problem = FindProblem(surface); !problem.empty())
            {
                RVX_SCENE_ERROR("The water of entity {} is not drawn: {}", entity.GetIndex(), problem);
                item.surface.size = Vec2(0.0f);
            }
            return item;
        }

        SceneECS::SceneEcsRuntime& m_scene;
    };
} // namespace

void WaterModule::Register(ModuleRegistry& registry)
{
    registry.Own<WaterSurface>();
    registry.AddRenderFeature(&CreateWaterRenderFeature);
}

std::unique_ptr<IWorldModule> WaterModule::CreateWorldModule(const WorldModuleContext& world)
{
    return std::make_unique<WaterWorldModule>(world.scene);
}
} // namespace RVX::Water
