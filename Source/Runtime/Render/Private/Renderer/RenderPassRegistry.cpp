#include "Renderer/RenderPassRegistry.h"
#include "Core/Log.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace RVX
{
    namespace
    {
        void SortPasses(std::vector<std::unique_ptr<IRenderPass>>& passes)
        {
            std::stable_sort(passes.begin(), passes.end(), [](const auto& a, const auto& b)
            {
                return a && (!b || a->GetPriority() < b->GetPriority());
            });
        }
    }

    size_t RenderPassRegistry::AllocateLookupSlot() noexcept
    {
        static std::atomic<size_t> next{0};
        return next.fetch_add(1, std::memory_order_relaxed);
    }

    void RenderPassRegistry::InvalidateLookups() noexcept
    {
        for (auto& lookup : m_lookups)
            lookup.store(nullptr, std::memory_order_relaxed);
    }

    RenderPassRegistry::RenderPassRegistry(RenderPassRegistry&& other) noexcept
        : m_storageExposed(other.m_storageExposed)
        , m_passes(std::move(other.m_passes))
    {
        other.InvalidateLookups();
    }

    RenderPassRegistry& RenderPassRegistry::operator=(RenderPassRegistry&& other) noexcept
    {
        if (this != &other)
        {
            // References to this vector and to the incoming elements can survive.
            m_storageExposed = m_storageExposed || other.m_storageExposed;
            InvalidateLookups();
            other.InvalidateLookups();
            m_passes = std::move(other.m_passes);
        }
        return *this;
    }

    void RenderPassRegistry::PrependOwnedPassesFrom(RenderPassRegistry& source)
    {
        if (&source == this || source.m_passes.empty())
            return;

        std::vector<std::unique_ptr<IRenderPass>> merged;
        merged.reserve(source.m_passes.size() + m_passes.size());
        source.InvalidateLookups();
        InvalidateLookups();
        for (auto& pass : source.m_passes)
            merged.push_back(std::move(pass));
        for (auto& pass : m_passes)
            merged.push_back(std::move(pass));
        source.m_passes.clear();
        SortPasses(merged);
        m_passes = std::move(merged);
        InvalidateLookups();
    }

    void RenderPassRegistry::AddPass(std::unique_ptr<IRenderPass> pass, IRHIDevice* device)
    {
        if (!pass)
            return;

        if (Log::GetCoreLogger())
        {
            RVX_CORE_DEBUG("SceneRenderer: Adding pass '{}'", pass->GetName());
        }
        pass->OnAdd(device);
        m_passes.push_back(std::move(pass));

        InvalidateLookups();
        SortPasses(m_passes);
        InvalidateLookups();
    }

    bool RenderPassRegistry::RemovePass(const char* name)
    {
        if (!name)
            return false;

        auto it = std::find_if(
            m_passes.begin(),
            m_passes.end(),
            [name](const std::unique_ptr<IRenderPass>& pass)
            {
                return pass && std::strcmp(pass->GetName(), name) == 0;
            });

        if (it == m_passes.end())
            return false;

        if (Log::GetCoreLogger())
        {
            RVX_CORE_DEBUG("SceneRenderer: Removing pass '{}'", name);
        }
        (*it)->OnRemove();
        InvalidateLookups();
        m_passes.erase(it);
        return true;
    }

    void RenderPassRegistry::Clear()
    {
        for (auto& pass : m_passes)
        {
            if (pass)
            {
                pass->OnRemove();
            }
        }
        InvalidateLookups();
        m_passes.clear();
    }

    std::vector<RenderPassStatus> RenderPassRegistry::GetPassStatuses() const
    {
        std::vector<RenderPassStatus> statuses;
        statuses.reserve(m_passes.size());

        for (const auto& pass : m_passes)
        {
            if (pass)
            {
                statuses.push_back(pass->GetStatus());
            }
        }

        std::stable_sort(
            statuses.begin(),
            statuses.end(),
            [](const RenderPassStatus& a, const RenderPassStatus& b)
            {
                return a.priority < b.priority;
            });

        return statuses;
    }

} // namespace RVX
