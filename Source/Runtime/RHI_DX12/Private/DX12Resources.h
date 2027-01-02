#pragma once

#include "DX12Common.h"
#include "DX12DescriptorHeap.h"
#include "RHI/RHIBuffer.h"
#include "RHI/RHITexture.h"
#include "RHI/RHISampler.h"
#include "RHI/RHIShader.h"
#include "RHI/RHIRayTracing.h"
#include "RHI/RHIDescriptor.h"
#include "RHI/RHISynchronization.h"
#include "RHI/RHIHeap.h"

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace RVX
{
    class DX12Device;

    // =============================================================================
    // DX12 Buffer
    // =============================================================================
    class DX12Buffer : public RHIBuffer
    {
    public:
        DX12Buffer(DX12Device* device, const RHIBufferDesc& desc);
        // Constructor for placed resources (external resource, memory owned by heap)
        DX12Buffer(DX12Device* device, ComPtr<ID3D12Resource> resource, const RHIBufferDesc& desc, bool ownsResource);
        ~DX12Buffer() override;

        // RHIBuffer interface
        uint64 GetSize() const override { return m_desc.size; }
        RHIBufferUsage GetUsage() const override { return m_desc.usage; }
        RHIMemoryType GetMemoryType() const override { return m_desc.memoryType; }
        uint32 GetStride() const override { return m_desc.stride; }
        void* Map() override;
        void Unmap() override;
        bool CommitMappedWrite() override;

        // DX12 Specific
        ID3D12Resource* GetResource() const { return m_resource.Get(); }
        D3D12_GPU_VIRTUAL_ADDRESS GetGPUVirtualAddress() const { return m_resource ? m_resource->GetGPUVirtualAddress() : 0; }

        const DX12DescriptorHandle& GetCBVHandle() const { return m_cbvHandle; }
        const DX12DescriptorHandle& GetSRVHandle() const { return m_srvHandle; }
        const DX12DescriptorHandle& GetUAVHandle() const { return m_uavHandle; }
        bool AreRequiredViewsValid() const { return m_requiredViewsValid; }
        /** @brief Write a view of a part of the buffer. Returns false if the part does not start and end at an element.
         */
        [[nodiscard]] bool CreatePartialView(bool unorderedAccess, uint64 offset, uint64 size,
                                             D3D12_CPU_DESCRIPTOR_HANDLE destination) const;

    private:
        void CreateViews();
        [[nodiscard]] D3D12_SHADER_RESOURCE_VIEW_DESC MakeSRVDesc(uint64 offset, uint64 size) const;
        [[nodiscard]] D3D12_UNORDERED_ACCESS_VIEW_DESC MakeUAVDesc(uint64 offset, uint64 size) const;
        [[nodiscard]] bool IsHostAccessReady() const noexcept;
        void* BeginMappedAccess();
        void* MapWriteRangeImpl(uint64 offset, uint64 size) override;
        RHIHostWriteReceipt CommitMappedWriteRangeImpl(
            uint64 offset, uint64 size) override;
        bool CancelMappedWriteRangeImpl(uint64 offset, uint64 size) override;

        DX12Device* m_device = nullptr;
        RHIBufferDesc m_desc;

        // Reverse member destruction releases the D3D resource, allocation,
        // then its allocator. The COM types keep the layout package-independent.
        ComPtr<IUnknown> m_allocatorOwner;
        ComPtr<IUnknown> m_allocationOwner;
        ComPtr<ID3D12Resource> m_resource;
        bool m_ownsResource = true;  // False for placed resources (memory owned by heap)

        DX12DescriptorHandle m_cbvHandle;
        DX12DescriptorHandle m_srvHandle;
        DX12DescriptorHandle m_uavHandle;
        bool m_requiredViewsValid = true;

        void* m_mappedData = nullptr;
        bool m_isMappedForAccess = false;
    };

    /** @brief DXR post-build compacted-size storage with one-shot query state. */
    class DX12AccelerationStructureCompactedSizeQuery final
        : public RHIAccelerationStructureCompactedSizeQuery
    {
    public:
        DX12AccelerationStructureCompactedSizeQuery(
            DX12Device* device,
            const RHIAccelerationStructureCompactedSizeQueryDesc& desc);

        uint32 GetCount() const override { return m_desc.count; }
        RHICommandQueueType GetQueueType() const override
        {
            return m_desc.queueType;
        }

        DX12Buffer* GetResultBuffer() const
        {
            return static_cast<DX12Buffer*>(m_resultBuffer.Get());
        }
        bool Reserve(uint32 firstQuery, uint32 queryCount);
        bool CanResolve(uint32 firstQuery, uint32 queryCount) const;
        void Commit();
        void Discard();

    private:
        enum class State : uint8
        {
            Available,
            Pending,
            Submitted,
        };

        DX12Device* m_device = nullptr;
        RHIAccelerationStructureCompactedSizeQueryDesc m_desc;
        RHIBufferRef m_resultBuffer;
        mutable std::mutex m_mutex;
        State m_state = State::Available;
        uint32 m_firstQuery = 0;
        uint32 m_queryCount = 0;
    };

    // =============================================================================
    // DX12 Texture
    // =============================================================================
    class DX12Texture : public RHITexture
    {
    public:
        DX12Texture(DX12Device* device, const RHITextureDesc& desc);
        DX12Texture(DX12Device* device, ComPtr<ID3D12Resource> resource, const RHITextureDesc& desc); // For swap chain
        ~DX12Texture() override = default;

        // RHITexture interface
        uint32 GetWidth() const override { return m_desc.width; }
        uint32 GetHeight() const override { return m_desc.height; }
        uint32 GetDepth() const override { return m_desc.depth; }
        uint32 GetMipLevels() const override { return m_desc.mipLevels; }
        uint32 GetArraySize() const override { return m_desc.arraySize; }
        RHIFormat GetFormat() const override { return m_desc.format; }
        RHITextureUsage GetUsage() const override { return m_desc.usage; }
        RHITextureDimension GetDimension() const override { return m_desc.dimension; }
        RHISampleCount GetSampleCount() const override { return m_desc.sampleCount; }

        // DX12 Specific
        ID3D12Resource* GetResource() const { return m_resource.Get(); }
        DXGI_FORMAT GetDXGIFormat() const { return m_dxgiFormat; }
        const RHITextureDesc& GetDesc() const { return m_desc; }

    private:
        RHITextureDesc m_desc;
        DXGI_FORMAT m_dxgiFormat = DXGI_FORMAT_UNKNOWN;

        ComPtr<IUnknown> m_allocatorOwner;
        ComPtr<IUnknown> m_allocationOwner;
        ComPtr<ID3D12Resource> m_resource;
    };

    // =============================================================================
    // DX12 Texture View
    // =============================================================================
    class DX12TextureView : public RHITextureView
    {
    public:
        DX12TextureView(DX12Device* device, RHITexture* texture, const RHITextureViewDesc& desc);
        ~DX12TextureView() override;

        // RHITextureView interface
        RHIFormat GetFormat() const override { return m_format; }
        const RHISubresourceRange& GetSubresourceRange() const override { return m_subresourceRange; }

        // DX12 Specific
        const DX12DescriptorHandle& GetSRVHandle() const { return m_srvHandle; }
        const DX12DescriptorHandle& GetUAVHandle() const { return m_uavHandle; }
        const DX12DescriptorHandle& GetRTVHandle() const { return m_rtvHandle; }
        const DX12DescriptorHandle& GetDSVHandle() const { return m_dsvHandle; }

    private:
        DX12Device* m_device = nullptr;
        RHIFormat m_format = RHIFormat::Unknown;
        RHISubresourceRange m_subresourceRange;

        DX12DescriptorHandle m_srvHandle;
        DX12DescriptorHandle m_uavHandle;
        DX12DescriptorHandle m_rtvHandle;
        DX12DescriptorHandle m_dsvHandle;
    };

    // =============================================================================
    // DX12 Sampler
    // =============================================================================
    class DX12Sampler : public RHISampler
    {
    public:
        DX12Sampler(DX12Device* device, const RHISamplerDesc& desc);
        ~DX12Sampler() override;

        const DX12DescriptorHandle& GetHandle() const { return m_handle; }
        const D3D12_SAMPLER_DESC& GetNativeDesc() const { return m_nativeDesc; }
        bool IsValid() const { return m_handle.IsValid(); }

    private:
        DX12Device* m_device = nullptr;
        DX12DescriptorHandle m_handle;
        D3D12_SAMPLER_DESC m_nativeDesc = {};
    };

    // =============================================================================
    // DX12 Shader
    // =============================================================================
    class DX12Shader : public RHIShader
    {
    public:
        DX12Shader(DX12Device* device, const RHIShaderDesc& desc);
        ~DX12Shader() override;

        // RHIShader interface
        RHIShaderStage GetStage() const override { return m_stage; }
        const std::vector<uint8>& GetBytecode() const override { return m_bytecode; }
        const char* GetEntryPoint() const { return m_entryPoint.c_str(); }

        D3D12_SHADER_BYTECODE GetD3D12Bytecode() const
        {
            return { m_bytecode.data(), m_bytecode.size() };
        }

    private:
        RHIShaderStage m_stage = RHIShaderStage::None;
        std::vector<uint8> m_bytecode;
        std::string m_entryPoint = "main";
    };

    // =============================================================================
    // DX12 Fence
    // =============================================================================
    class DX12Fence : public RHIFence
    {
    public:
        DX12Fence(DX12Device* device, uint64 initialValue);
        ~DX12Fence() override;

        // RHIFence interface
        uint64 GetCompletedValue() const override;
        void Signal(uint64 value) override;
        void SignalOnQueue(uint64 value, RHICommandQueueType queueType) override;
        void Wait(uint64 value, uint64 timeoutNs) override;

        // DX12 Specific
        ID3D12Fence* GetFence() const { return m_fence.Get(); }
        uint64 AllocateSignalValue();

    private:
        void TrackSubmittedValue(uint64 value);

        DX12Device* m_device = nullptr;
        ComPtr<ID3D12Fence> m_fence;
        HANDLE m_event = nullptr;
        std::atomic<uint64> m_nextSignalValue{1};
    };

    // =============================================================================
    // DX12 Acceleration Structure
    // =============================================================================
    class DX12AccelerationStructure : public RHIAccelerationStructure
    {
    public:
        DX12AccelerationStructure(DX12Device* device, const RHIAccelerationStructureDesc& desc);
        ~DX12AccelerationStructure() override = default;

        RHIAccelerationStructureType GetType() const override { return m_desc.type; }
        uint64 GetSize() const override { return m_desc.size; }
        uint64 GetGPUVirtualAddress() const override;
        RHIBuffer* GetStorageBuffer() const override
        {
            return m_storageBuffer.Get();
        }

        ID3D12Resource* GetResource() const;

        bool HasSubmittedBuild() const noexcept
        {
            return m_hasSubmittedBuild.load(std::memory_order_acquire);
        }
        bool SubmittedBuildAllowsCompaction() const noexcept
        {
            return HasSubmittedBuild() &&
                   (m_submittedBuildFlags.load(std::memory_order_acquire) &
                    static_cast<uint32>(
                        RHIAccelerationStructureBuildFlags::AllowCompaction)) != 0;
        }
        bool SubmittedBuildWasOnQueue(RHICommandQueueType queueType) const noexcept
        {
            return HasSubmittedBuild() &&
                   m_submittedBuildQueueType.load(std::memory_order_acquire) ==
                       static_cast<uint8>(queueType);
        }
        void CommitSubmittedBuildFlags(
            RHIAccelerationStructureBuildFlags flags,
            RHICommandQueueType queueType) noexcept
        {
            m_submittedBuildQueueType.store(
                static_cast<uint8>(queueType), std::memory_order_relaxed);
            m_submittedBuildFlags.store(
                static_cast<uint32>(flags), std::memory_order_release);
            m_hasSubmittedBuild.store(true, std::memory_order_release);
        }

    private:
        DX12Device* m_device = nullptr;
        RHIAccelerationStructureDesc m_desc;
        RHIBufferRef m_storageBuffer;
        std::atomic<uint32> m_submittedBuildFlags{0};
        std::atomic<uint8> m_submittedBuildQueueType{
            static_cast<uint8>(RHICommandQueueType::Graphics)};
        std::atomic<bool> m_hasSubmittedBuild{false};
    };

    // =============================================================================
    // DX12 Heap (for Memory Aliasing / Placed Resources)
    // =============================================================================
    class DX12Heap : public RHIHeap
    {
    public:
        DX12Heap(DX12Device* device, const RHIHeapDesc& desc);
        ~DX12Heap() override;

        // RHIHeap interface
        uint64 GetSize() const override { return m_size; }
        RHIHeapType GetType() const override { return m_type; }
        RHIHeapFlags GetFlags() const override { return m_flags; }

        // DX12 Specific
        ID3D12Heap* GetHeap() const { return m_heap.Get(); }

    private:
        DX12Device* m_device = nullptr;
        ComPtr<ID3D12Heap> m_heap;
        uint64 m_size = 0;
        RHIHeapType m_type = RHIHeapType::Default;
        RHIHeapFlags m_flags = RHIHeapFlags::AllowAll;
    };

    // =============================================================================
    // Factory Functions
    // =============================================================================
    RHIBufferRef CreateDX12Buffer(DX12Device* device, const RHIBufferDesc& desc);
    RHITextureRef CreateDX12Texture(DX12Device* device, const RHITextureDesc& desc);
    RHITextureRef CreateDX12TextureFromResource(DX12Device* device, ComPtr<ID3D12Resource> resource, const RHITextureDesc& desc);
    RHITextureViewRef CreateDX12TextureView(DX12Device* device, RHITexture* texture, const RHITextureViewDesc& desc);
    RHISamplerRef CreateDX12Sampler(DX12Device* device, const RHISamplerDesc& desc);
    RHIShaderRef CreateDX12Shader(DX12Device* device, const RHIShaderDesc& desc);
    RHIAccelerationStructureRef CreateDX12AccelerationStructure(DX12Device* device, const RHIAccelerationStructureDesc& desc);
    RHIAccelerationStructureCompactedSizeQueryRef
    CreateDX12AccelerationStructureCompactedSizeQuery(
        DX12Device* device,
        const RHIAccelerationStructureCompactedSizeQueryDesc& desc);
    RHIFenceRef CreateDX12Fence(DX12Device* device, uint64 initialValue);
    void WaitForDX12Fence(DX12Device* device, RHIFence* fence, uint64 value);

    // Heap functions (for Memory Aliasing)
    RHIHeapRef CreateDX12Heap(DX12Device* device, const RHIHeapDesc& desc);
    RHITextureRef CreateDX12PlacedTexture(DX12Device* device, RHIHeap* heap, uint64 offset, const RHITextureDesc& desc);
    RHIBufferRef CreateDX12PlacedBuffer(DX12Device* device, RHIHeap* heap, uint64 offset, const RHIBufferDesc& desc);

} // namespace RVX
