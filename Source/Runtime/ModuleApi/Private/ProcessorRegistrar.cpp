#include "ModuleApi/ProcessorRegistrar.h"

namespace RVX
{
void ProcessorRegistrar::Add(ECS::ProcessorDescriptor descriptor)
{
    const std::string prefix = m_module + ".";
    descriptor.name = prefix + descriptor.name;
    for (std::string& name : descriptor.before)
    {
        name = prefix + name;
    }
    for (std::string& name : descriptor.after)
    {
        name = prefix + name;
    }
    descriptor.group = m_module;
    descriptor.groupOrder = m_position;
    m_descriptors.push_back(std::move(descriptor));
}
} // namespace RVX
