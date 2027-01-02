#include "Water/WaterModule.h"

#include "RiverRenderFeature.h"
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
                .access = {.reads = {typeid(WaterSurface), typeid(River), typeid(SceneECS::RenderWorldTransform),
                                     typeid(SceneECS::Active)}},
                .run =
                    [this](ECS::Registry& registry)
                {
                    Publish<WaterSurface>(registry, &MakeWaterItem);
                    Publish<River>(registry, &MakeRiverItem);
                },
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
        /** @p makeItem is only called when the fragment or the place of its entity has changed. */
        template<typename Fragment, typename Item>
        void Publish(ECS::Registry& registry, Item (*makeItem)(ECS::EntityHandle, const Fragment&, const Mat4&))
        {
            registry
                .Query<ECS::Read<Fragment>, ECS::Read<SceneECS::RenderWorldTransform>, ECS::Read<SceneECS::Active>>()
                .Each(
                    [&](ECS::EntityHandle entity, const Fragment& fragment,
                        const SceneECS::RenderWorldTransform& transform, const SceneECS::Active& active)
                    {
                        if (!active.value)
                        {
                            return;
                        }
                        const uint64 revision = registry.GetFragmentWriteVersion<Fragment>(entity) +
                            registry.GetFragmentWriteVersion<SceneECS::RenderWorldTransform>(entity);
                        m_scene.GetRenderChannels().Publish<Item>(
                            entity, revision, [&] { return makeItem(entity, fragment, transform.matrix); });
                    });
        }

        [[nodiscard]] static WaterRenderItem MakeWaterItem(ECS::EntityHandle entity, const WaterSurface& surface,
                                                           const Mat4& transform)
        {
            WaterRenderItem item{.position = Vec3(transform[3]), .surface = surface};
            if (const std::string problem = FindProblem(surface); !problem.empty())
            {
                RVX_SCENE_ERROR("The water of entity {} is not drawn: {}", entity.GetIndex(), problem);
                item.surface.size = Vec2(0.0f);
            }
            return item;
        }

        [[nodiscard]] static RiverRenderItem MakeRiverItem(ECS::EntityHandle entity, const River& river,
                                                           const Mat4& transform)
        {
            if (const std::string problem = FindProblem(river); !problem.empty())
            {
                RVX_SCENE_ERROR("The river of entity {} is not drawn: {}", entity.GetIndex(), problem);
                return {};
            }
            RiverRenderItem item;
            item.ribbon = std::make_shared<const std::vector<RiverVertex>>(BuildRiverRibbon(river, transform));
            item.speed = river.speed;
            item.color = river.color;
            return item;
        }

        SceneECS::SceneEcsRuntime& m_scene;
    };
} // namespace

void WaterModule::Register(ModuleRegistry& registry)
{
    registry.Own<WaterSurface, River>();
    registry.AddRenderFeature(&CreateWaterRenderFeature);
    registry.AddRenderFeature(&CreateRiverRenderFeature);
}

std::unique_ptr<IWorldModule> WaterModule::CreateWorldModule(const WorldModuleContext& world)
{
    return std::make_unique<WaterWorldModule>(world.scene);
}
} // namespace RVX::Water
