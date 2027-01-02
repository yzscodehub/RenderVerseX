#include "Render/Pipelines/PipelineStateStore.h"

namespace RVX
{
    const RHIPipelineRef* PipelineStateStore::Find(uint64 stateHash) const noexcept
    {
        const auto found = m_pipelines.find(stateHash);
        return found != m_pipelines.end() ? &found->second : nullptr;
    }

    void PipelineStateStore::Store(uint64 stateHash, const RHIPipelineRef& pipeline)
    {
        m_pipelines[stateHash] = pipeline;
    }

    void PipelineStateStore::RemoveMatching(
        const std::function<bool(const RHIPipelineRef&)>& predicate)
    {
        for (auto current = m_pipelines.begin(); current != m_pipelines.end();)
        {
            if (predicate(current->second))
                current = m_pipelines.erase(current);
            else
                ++current;
        }
    }

    void PipelineStateStore::Clear() noexcept
    {
        m_pipelines.clear();
    }
} // namespace RVX
