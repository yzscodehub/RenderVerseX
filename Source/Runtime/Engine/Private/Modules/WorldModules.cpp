#include "WorldModules.h"

namespace RVX
{
namespace
{
    void ReleaseEntities(IWorldModule& module, SceneECS::SceneEcsRuntime& scene, SceneECS::CleanupDomainMask domain,
                         ECS::ProcessorExecutionContext& context)
    {
        const std::vector<ECS::EntityHandle> entities = scene.GetEntitiesToRelease(domain);
        if (entities.empty())
        {
            return;
        }
        ReleaseReceipt receipt;
        module.Release(entities, receipt);
        for (const ECS::EntityHandle entity : receipt.GetConfirmed())
        {
            if (!scene.AcknowledgeCleanup(entity, domain))
            {
                context.ReportFailure("The module confirmed an entity that it was not asked about.");
                return;
            }
        }
    }
} // namespace

bool WorldModules::Create(const ModuleHost& host, SceneECS::SceneEcsRuntime& scene, std::string& outError)
{
    uint32 position = 0;
    for (const ModuleHost::Entry& entry : host.GetModules())
    {
        const std::string& name = entry.info.name;
        std::unique_ptr<IWorldModule> created =
            entry.module->CreateWorldModule({.scene = scene, .services = host.GetServices()});
        const std::vector<SceneECS::OwnedFragment>& fragments = entry.registry.GetFragments();
        if (created == nullptr)
        {
            if (!fragments.empty())
            {
                outError = "Module '" + name + "' owns fragments but has no part in the World that could release them";
                return false;
            }
            continue;
        }
        IWorldModule& module = *created;
        m_modules.push_back(std::move(created));

        // The modules run after the systems of the core, which use the group order 0.
        ProcessorRegistrar registrar(name, ++position);
        module.RegisterProcessors(registrar);
        if (!fragments.empty())
        {
            const SceneECS::CleanupDomainMask domain = scene.RegisterFragmentOwner(name, fragments);
            if (domain == 0)
            {
                outError = "Module '" + name + "' cannot own its fragments";
                return false;
            }
            registrar.Add({
                .name = "Release",
                .phase = ECS::ProcessorPhase::EndFrameCleanup,
                .order = UINT32_MAX,
                .runWithContext = [&module, &scene, domain](ECS::ProcessorExecutionContext& context)
                { ReleaseEntities(module, scene, domain, context); },
            });
        }
        std::vector<ECS::ProcessorDescriptor> processors = registrar.TakeAll();
        if (!processors.empty() && !scene.RegisterProcessors(std::move(processors)))
        {
            outError = "The processors of module '" + name + "' were rejected";
            return false;
        }
    }
    return true;
}

void WorldModules::Clear() noexcept
{
    while (!m_modules.empty())
    {
        m_modules.pop_back();
    }
}
} // namespace RVX
