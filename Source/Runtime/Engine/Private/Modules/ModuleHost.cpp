#include "ModuleHost.h"

#include "Core/Log.h"

#include <algorithm>
#include <unordered_map>

namespace RVX
{
bool ModuleHost::Add(std::unique_ptr<IModule> module)
{
    if (m_registered || module == nullptr)
    {
        return false;
    }
    ModuleInfo info = module->GetInfo();
    m_modules.push_back({std::move(module), std::move(info), {}});
    return true;
}

bool ModuleHost::Register(std::string& outError)
{
    if (!Sort(outError))
    {
        return false;
    }
    m_services.Clear();
    for (Entry& entry : m_modules)
    {
        entry.registry = {};
        entry.module->Register(entry.registry);
        for (const auto& [type, service] : entry.registry.GetServices())
        {
            if (!m_services.Add(type, service))
            {
                outError = "Module '" + entry.info.name + "' offers a service that another module has: " + type.name();
                return false;
            }
        }
    }
    m_registered = true;
    return true;
}

bool ModuleHost::Start(std::string& outError)
{
    for (; m_startedCount < m_modules.size(); ++m_startedCount)
    {
        const Entry& entry = m_modules[m_startedCount];
        if (!entry.module->Start(m_services))
        {
            outError = "Module '" + entry.info.name + "' did not start";
            Stop();
            return false;
        }
    }
    return true;
}

void ModuleHost::Stop() noexcept
{
    while (m_startedCount > 0)
    {
        m_modules[--m_startedCount].module->Stop();
    }
}

bool ModuleHost::Sort(std::string& outError)
{
    std::unordered_map<std::string, size_t> positions;
    for (size_t i = 0; i < m_modules.size(); ++i)
    {
        const std::string& name = m_modules[i].info.name;
        if (name.empty() || !positions.emplace(name, i).second)
        {
            outError = name.empty() ? "A module has no name" : "Module '" + name + "' was added twice";
            return false;
        }
    }

    // Take the first module whose dependencies are all placed, so that the order of adding decides the rest.
    std::vector<bool> placed(m_modules.size(), false);
    const auto isPlaced = [&](const std::string& name)
    {
        const auto found = positions.find(name);
        return found == positions.end() || placed[found->second];
    };
    for (const Entry& entry : m_modules)
    {
        for (const std::string& name : entry.info.required)
        {
            if (!positions.contains(name))
            {
                outError = "Module '" + entry.info.name + "' needs the module '" + name + "', which was not added";
                return false;
            }
        }
    }
    std::vector<size_t> order;
    while (order.size() < m_modules.size())
    {
        size_t next = 0;
        while (next < m_modules.size() &&
               (placed[next] || !std::ranges::all_of(m_modules[next].info.required, isPlaced) ||
                !std::ranges::all_of(m_modules[next].info.optional, isPlaced)))
        {
            ++next;
        }
        if (next == m_modules.size())
        {
            outError = "These modules need each other:";
            for (size_t i = 0; i < m_modules.size(); ++i)
            {
                outError += placed[i] ? "" : " " + m_modules[i].info.name;
            }
            return false;
        }
        placed[next] = true;
        order.push_back(next);
    }
    std::vector<Entry> sorted;
    sorted.reserve(order.size());
    for (const size_t position : order)
    {
        sorted.push_back(std::move(m_modules[position]));
    }
    m_modules = std::move(sorted);
    return true;
}
} // namespace RVX
