#include "Particle/ParticleModule.h"

#include "ParticleRenderFeature.h"
#include "ParticleSimulation.h"

#include "Core/Log.h"
#include "ECS/Query.h"
#include "ModuleApi/RuntimeObjectTable.h"
#include "Scene/ECS/SceneEcsRuntime.h"

#include <algorithm>

namespace RVX::Particle
{
namespace
{
    class ParticleWorldModule final : public IWorldModule
    {
    public:
        explicit ParticleWorldModule(SceneECS::SceneEcsRuntime& scene)
            : m_scene(scene), m_effects([](Effect&) { return true; })
        {
        }

        void RegisterProcessors(ProcessorRegistrar& processors) override
        {
            // Particles only matter for the picture, so they follow the frames and not the fixed step.
            processors.Add({
                .name = "Simulate",
                .phase = ECS::ProcessorPhase::Feature,
                .access = {.reads = {typeid(ParticleEmitter), typeid(SceneECS::RenderWorldTransform),
                                     typeid(SceneECS::Active)}},
                .runWithContext = [this](ECS::ProcessorExecutionContext& context) { Simulate(context); },
            });
        }

        void Release(std::span<const ECS::EntityHandle> entities, ReleaseReceipt& receipt) override
        {
            m_effects.Release(entities, receipt);
        }

    private:
        struct Source
        {
            ParticleEmitter emitter;
            Mat4 transform{1.0f};
            uint64 revision = 0;
        };

        struct Effect
        {
            ParticleSimulation simulation;
            /** The values that were checked last, and whether they can be used. */
            std::optional<uint64> revision;
            bool isUsable = false;
        };

        void Simulate(ECS::ProcessorExecutionContext& context)
        {
            std::vector<std::pair<ECS::EntityHandle, Source>> sources;
            context.registry
                .Query<ECS::Read<ParticleEmitter>, ECS::Read<SceneECS::RenderWorldTransform>,
                       ECS::Read<SceneECS::Active>>()
                .Each(
                    [&](ECS::EntityHandle entity, const ParticleEmitter& emitter,
                        const SceneECS::RenderWorldTransform& transform, const SceneECS::Active& active)
                    {
                        if (active.value)
                        {
                            const uint64 revision = context.registry.GetFragmentWriteVersion<ParticleEmitter>(entity);
                            sources.push_back({entity, {emitter, transform.matrix, revision}});
                        }
                    });

            ++m_frame;
            // A long pause, for example while something loads, must not turn into many steps.
            const auto seconds = static_cast<float32>(std::min(context.deltaSeconds, 0.25));
            m_effects.Synchronize<Source>(
                sources,
                [](ECS::EntityHandle entity, const Source& source)
                {
                    Effect effect{.simulation = ParticleSimulation(source.emitter.seed)};
                    Check(entity, source, effect);
                    if (effect.isUsable)
                    {
                        effect.simulation.Advance(source.emitter, source.transform, source.emitter.warmup);
                    }
                    return std::optional(std::move(effect));
                },
                [&](ECS::EntityHandle entity, const Source& source, Effect& effect)
                {
                    Check(entity, source, effect);
                    if (!effect.isUsable)
                    {
                        return;
                    }
                    effect.simulation.Advance(source.emitter, source.transform, seconds);
                    if (effect.simulation.GetCount() != 0)
                    {
                        m_scene.GetRenderChannels().Publish<ParticleRenderItem>(
                            entity, m_frame,
                            [&]
                            {
                                return ParticleRenderItem{.detail = source.emitter.detail,
                                                          .softness = source.emitter.softness,
                                                          .particles = effect.simulation.Capture(source.emitter)};
                            });
                    }
                });
        }

        /** Look at the values once after every change, so that a mistake is reported once. */
        static void Check(ECS::EntityHandle entity, const Source& source, Effect& effect)
        {
            if (effect.revision == source.revision)
            {
                return;
            }
            const std::string problem = FindProblem(source.emitter);
            effect.revision = source.revision;
            effect.isUsable = problem.empty();
            if (!effect.isUsable)
            {
                RVX_SCENE_ERROR("The particles of entity {} are not shown: {}", entity.GetIndex(), problem);
            }
        }

        SceneECS::SceneEcsRuntime& m_scene;
        RuntimeObjectTable<Effect> m_effects;
        uint64 m_frame = 0;
    };
} // namespace

void ParticleModule::Register(ModuleRegistry& registry)
{
    registry.Own<ParticleEmitter>();
    registry.AddRenderFeature(&CreateParticleRenderFeature);
}

std::unique_ptr<IWorldModule> ParticleModule::CreateWorldModule(const WorldModuleContext& world)
{
    return std::make_unique<ParticleWorldModule>(world.scene);
}
} // namespace RVX::Particle
