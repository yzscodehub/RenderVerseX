#pragma once

#include "Render/Passes/IRenderPass.h"
#include "RHI/RHIDevice.h"

#include <array>
#include <atomic>
#include <memory>
#include <type_traits>
#include <vector>

namespace RVX
{
    class RenderPassRegistry
    {
    public:
        RenderPassRegistry() = default;
        RenderPassRegistry(RenderPassRegistry&& other) noexcept;
        RenderPassRegistry& operator=(RenderPassRegistry&& other) noexcept;

        void AddPass(std::unique_ptr<IRenderPass> pass, IRHIDevice* device);
        bool RemovePass(const char* name);
        void Clear();

        size_t GetPassCount() const { return m_passes.size(); }
        std::vector<std::unique_ptr<IRenderPass>>& GetPasses()
        {
            // A caller may keep the vector reference even across Clear().
            m_storageExposed = true;
            InvalidateLookups();
            return m_passes;
        }
        const std::vector<std::unique_ptr<IRenderPass>>& GetPasses() const { return m_passes; }
        std::vector<RenderPassStatus> GetPassStatuses() const;
        size_t GetLookupScanCount() const noexcept
        {
            return m_lookupScans.load(std::memory_order_relaxed);
        }

    private:
        friend class DefaultRenderPassBundle;
        void PrependOwnedPassesFrom(RenderPassRegistry& source);
        void InvalidateLookups() noexcept;
        static size_t AllocateLookupSlot() noexcept;

        // Cache the adjusted result of the first successful cast, including
        // cross-casts. Concurrent readers may compute the same result twice.
        // Structural mutations still require exclusive access.
        template <typename T>
        T* FindFirst() const noexcept
        {
            static const size_t slot = AllocateLookupSlot();
            const bool cacheable = !m_storageExposed && slot < m_lookups.size();
            if (cacheable)
            {
                if (void* value = m_lookups[slot].load(std::memory_order_relaxed))
                {
                    return value == &s_missing ? nullptr : static_cast<T*>(value);
                }
            }

            m_lookupScans.fetch_add(1, std::memory_order_relaxed);
            T* result = nullptr;
            for (const auto& pass : m_passes)
            {
                result = dynamic_cast<T*>(pass.get());
                if (result)
                    break;
            }
            if (cacheable)
            {
                m_lookups[slot].store(result ? static_cast<void*>(result) : &s_missing,
                                      std::memory_order_relaxed);
            }
            return result;
        }

        // Keep noexcept lookup allocation-free. There are 13 built-in query
        // types. Additional types beyond this budget retain linear semantics.
        static inline char s_missing{};
        mutable std::array<std::atomic<void*>, 64> m_lookups{};
        mutable std::atomic<size_t> m_lookupScans{0};
        bool m_storageExposed = false;
        std::vector<std::unique_ptr<IRenderPass>> m_passes;
    };

} // namespace RVX
