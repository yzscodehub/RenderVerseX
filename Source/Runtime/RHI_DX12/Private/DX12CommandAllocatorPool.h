#pragma once

#include "DX12Common.h"
#include <mutex>
#include <queue>
#include <vector>
#include <array>

namespace RVX
{
    class DX12Device;

    // =============================================================================
    // DX12 Command Allocator Pool
    // Manages reusable command allocators per queue type
    // =============================================================================
    class DX12CommandAllocatorPool
    {
    public:
        DX12CommandAllocatorPool() = default;
        ~DX12CommandAllocatorPool() = default;

        // =========================================================================
        // Lifecycle
        // =========================================================================
        
        /**
         * @brief Initialize the allocator pool
         * @param device The DX12 device
         */
        void Initialize(DX12Device* device);
        
        /**
         * @brief Shutdown and release all allocators
         */
        void Shutdown();

        // =========================================================================
        // Allocator Management
        // =========================================================================
        
        /**
         * @brief Acquire an available command allocator
         * @param type The command list type (Direct, Compute, Copy)
         * @return A ready-to-use allocator, or nullptr on failure
         */
        ComPtr<ID3D12CommandAllocator> Acquire(D3D12_COMMAND_LIST_TYPE type);
        
        // Keep the caller's reference intact until the queue accepted the
        // signal and the pending list owns the allocator. Failure requires a
        // device drain outside the pool lock before releasing that reference.
        [[nodiscard]] HRESULT Release(ComPtr<ID3D12CommandAllocator>& allocator,
                                      D3D12_COMMAND_LIST_TYPE type,
                                      ID3D12CommandQueue* queue);

        // Recycle allocators whose work has completed.
        void Tick();

        /**
         * @brief Get pool statistics
         */
        struct PoolStats
        {
            uint32 totalAllocators = 0;
            uint32 availableAllocators = 0;
            uint32 pendingAllocators = 0;
        };
        PoolStats GetStats() const;

    private:
        static constexpr uint32 TYPE_COUNT = 3;  // Direct, Compute, Copy
        
        static uint32 TypeToIndex(D3D12_COMMAND_LIST_TYPE type)
        {
            switch (type)
            {
                case D3D12_COMMAND_LIST_TYPE_DIRECT:  return 0;
                case D3D12_COMMAND_LIST_TYPE_COMPUTE: return 1;
                case D3D12_COMMAND_LIST_TYPE_COPY:    return 2;
                default: return 0;
            }
        }

        struct PendingAllocator
        {
            ComPtr<ID3D12CommandAllocator> allocator;
            uint64 fenceValue;
        };

        void RecycleCompletedLocked(uint32 index);

        DX12Device* m_device = nullptr;
        std::array<ComPtr<ID3D12Fence>, TYPE_COUNT> m_fences;
        std::array<uint64, TYPE_COUNT> m_nextFenceValues = {};
        
        std::array<std::vector<ComPtr<ID3D12CommandAllocator>>, TYPE_COUNT> m_availableAllocators;
        std::array<std::queue<PendingAllocator>, TYPE_COUNT> m_pendingAllocators;
        std::mutex m_mutex;
    };

} // namespace RVX
