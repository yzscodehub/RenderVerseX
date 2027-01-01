#include "DX12Device.h"
#include "DX12Resources.h"
#include "DX12SwapChain.h"
#include "DX12CommandContext.h"
#include "DX12Pipeline.h"
#include "DX12Query.h"
#include "DX12Upload.h"
#include "Core/Log.h"
#include "RHI/RHICreationTiming.h"
#include "RHI/RHIPipelineValidation.h"
#include "RHI/RHITexture.h"

#ifdef RVX_USE_D3D12MA
#define D3D12MA_D3D12_HEADERS_ALREADY_INCLUDED
#include <D3D12MemAlloc.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace RVX
{
    static_assert(sizeof(IndirectDrawIndexedCommand) ==
                      sizeof(D3D12_DRAW_INDEXED_ARGUMENTS),
                  "DX12 indexed indirect execution must use the shared command layout.");

    bool IsDX12TerminalDeviceLossReason(HRESULT reason) noexcept
    {
        switch (reason)
        {
            case DXGI_ERROR_DEVICE_HUNG:
            case DXGI_ERROR_DEVICE_REMOVED:
            case DXGI_ERROR_DEVICE_RESET:
            case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
            case DXGI_ERROR_INVALID_CALL:
                return true;
            default:
                return false;
        }
    }

    namespace
    {
        // SDK INFO/MESSAGE filtering does not hide validation problems. Reject
        // allow-lists or ID/category filters whose severity cannot be proven.
        bool AreCriticalDX12MessagesVisible(ID3D12InfoQueue& queue, bool retrieval)
        {
            SIZE_T size = 0;
            HRESULT result = retrieval ? queue.GetRetrievalFilter(nullptr, &size)
                                       : queue.GetStorageFilter(nullptr, &size);
            if (FAILED(result) || size < sizeof(D3D12_INFO_QUEUE_FILTER)) return false;
            std::vector<uint8> bytes(size);
            auto* filter = reinterpret_cast<D3D12_INFO_QUEUE_FILTER*>(bytes.data());
            result = retrieval ? queue.GetRetrievalFilter(filter, &size)
                               : queue.GetStorageFilter(filter, &size);
            if (FAILED(result)) return false;
            if (filter->AllowList.NumCategories || filter->AllowList.NumIDs ||
                filter->AllowList.NumSeverities || filter->DenyList.NumCategories ||
                filter->DenyList.NumIDs) return false;
            for (UINT i = 0; i < filter->DenyList.NumSeverities; ++i)
            {
                const auto severity = filter->DenyList.pSeverityList[i];
                if (severity != D3D12_MESSAGE_SEVERITY_INFO &&
                    severity != D3D12_MESSAGE_SEVERITY_MESSAGE) return false;
            }
            return true;
        }

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS ToD3D12ASBuildFlags(
            RHIAccelerationStructureBuildFlags flags)
        {
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS result =
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE;

            if (HasFlag(flags, RHIAccelerationStructureBuildFlags::AllowUpdate))
                result |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
            if (HasFlag(flags, RHIAccelerationStructureBuildFlags::AllowCompaction))
                result |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
            if (HasFlag(flags, RHIAccelerationStructureBuildFlags::PreferFastTrace))
                result |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
            if (HasFlag(flags, RHIAccelerationStructureBuildFlags::PreferFastBuild))
                result |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
            if (HasFlag(flags, RHIAccelerationStructureBuildFlags::MinimizeMemory))
                result |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_MINIMIZE_MEMORY;

            return result;
        }

        bool ValidateDX12ASBuildFlags(const RHICapabilities& capabilities,
                                      RHIAccelerationStructureBuildFlags flags,
                                      const char* operation)
        {
            if (HasFlag(flags, RHIAccelerationStructureBuildFlags::AllowCompaction) &&
                !capabilities.supportsAccelerationStructureCompaction)
            {
                RVX_RHI_ERROR("DX12 {} rejected: AllowCompaction requires acceleration structure compaction support",
                              operation);
                return false;
            }

            return true;
        }
        D3D12_RAYTRACING_GEOMETRY_FLAGS ToD3D12GeometryFlags(RHIRayTracingGeometryFlags flags)
        {
            D3D12_RAYTRACING_GEOMETRY_FLAGS result = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
            if (HasFlag(flags, RHIRayTracingGeometryFlags::Opaque))
                result |= D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            if (HasFlag(flags, RHIRayTracingGeometryFlags::NoDuplicateAnyHitInvocation))
                result |= D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION;
            return result;
        }

        bool TryAddDX12GPUVirtualAddress(D3D12_GPU_VIRTUAL_ADDRESS baseAddress,
                                         uint64 offset,
                                         D3D12_GPU_VIRTUAL_ADDRESS& result)
        {
            result = 0;
            if (baseAddress == 0)
            {
                return false;
            }

            const uint64 baseAddress64 = static_cast<uint64>(baseAddress);
            if (offset > std::numeric_limits<uint64>::max() - baseAddress64)
            {
                return false;
            }

            result = static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(baseAddress64 + offset);
            return result != 0;
        }

        std::string FormatDX12DriverVersion(const LARGE_INTEGER& version)
        {
            const uint32 highPart = static_cast<uint32>(version.HighPart);
            const uint32 lowPart = version.LowPart;
            return std::to_string((highPart >> 16U) & 0xFFFFU) + "." +
                   std::to_string(highPart & 0xFFFFU) + "." +
                   std::to_string((lowPart >> 16U) & 0xFFFFU) + "." +
                   std::to_string(lowPart & 0xFFFFU);
        }

        D3D12_GPU_VIRTUAL_ADDRESS GetDX12BufferAddress(RHIBuffer* buffer, uint64 offset = 0)
        {
            auto* dx12Buffer = static_cast<DX12Buffer*>(buffer);
            if (!dx12Buffer || !dx12Buffer->GetResource())
                return 0;

            D3D12_GPU_VIRTUAL_ADDRESS address = 0;
            return TryAddDX12GPUVirtualAddress(dx12Buffer->GetGPUVirtualAddress(), offset, address) ? address : 0;
        }

        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> BuildDX12GeometryDescs(
            const RHIBottomLevelASDesc& desc)
        {
            std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries;
            geometries.reserve(desc.geometries.size());

            for (const RHIRayTracingGeometryDesc& geometry : desc.geometries)
            {
                D3D12_RAYTRACING_GEOMETRY_DESC d3dGeometry = {};
                d3dGeometry.Flags = ToD3D12GeometryFlags(geometry.flags);

                if (geometry.type == RHIRayTracingGeometryType::Triangles)
                {
                    const RHIRayTracingTrianglesDesc& triangles = geometry.triangles;
                    d3dGeometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
                    d3dGeometry.Triangles.VertexBuffer.StartAddress =
                        GetDX12BufferAddress(triangles.vertexBuffer, triangles.vertexOffset);
                    d3dGeometry.Triangles.VertexBuffer.StrideInBytes = triangles.vertexStride;
                    d3dGeometry.Triangles.VertexCount = triangles.vertexCount;
                    d3dGeometry.Triangles.VertexFormat = ToDXGIFormat(triangles.vertexFormat);
                    d3dGeometry.Triangles.IndexBuffer =
                        triangles.indexBuffer ? GetDX12BufferAddress(triangles.indexBuffer, triangles.indexOffset) : 0;
                    d3dGeometry.Triangles.IndexCount = triangles.indexBuffer ? triangles.indexCount : 0;
                    d3dGeometry.Triangles.IndexFormat =
                        triangles.indexBuffer ? ToDXGIFormat(triangles.indexFormat) : DXGI_FORMAT_UNKNOWN;
                    d3dGeometry.Triangles.Transform3x4 =
                        triangles.transformBuffer ? GetDX12BufferAddress(triangles.transformBuffer, triangles.transformOffset) : 0;
                }
                else
                {
                    const RHIRayTracingAABBDesc& aabbs = geometry.aabbs;
                    d3dGeometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS;
                    d3dGeometry.AABBs.AABBCount = aabbs.count;
                    d3dGeometry.AABBs.AABBs.StartAddress = GetDX12BufferAddress(aabbs.aabbBuffer, aabbs.offset);
                    d3dGeometry.AABBs.AABBs.StrideInBytes = aabbs.stride;
                }

                geometries.push_back(d3dGeometry);
            }

            return geometries;
        }

        RHIAccelerationStructureBuildSizes ToRHIBuildSizes(
            const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO& info)
        {
            RHIAccelerationStructureBuildSizes sizes;
            // Native prebuild requirements are byte counts, not necessarily
            // allocation-aligned (e.g. a two-instance TLAS can require 2176).
            // RHI AS allocations require aligned sizes. Preserve zero/error
            // results and reject overflow rather than weakening that contract.
            constexpr uint64 mask = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT - 1;
            if (info.ResultDataMaxSizeInBytes > std::numeric_limits<uint64>::max() - mask)
            {
                return {};
            }
            sizes.accelerationStructureSize = (info.ResultDataMaxSizeInBytes + mask) & ~mask;
            sizes.buildScratchSize = info.ScratchDataSizeInBytes;
            sizes.updateScratchSize = info.UpdateScratchDataSizeInBytes;
            return sizes;
        }
    } // namespace

    // =============================================================================
    // Factory Function
    // =============================================================================
    std::unique_ptr<IRHIDevice> CreateDX12Device(const RHIDeviceDesc& desc)
    {
        auto device = std::make_unique<DX12Device>();
        if (!device->Initialize(desc))
        {
            RVX_RHI_ERROR("Failed to create DX12 Device");
            return nullptr;
        }
        return device;
    }

    bool IsDX12Available()
    {
        // Try to create a minimal DXGI factory to check DX12 availability
        ComPtr<IDXGIFactory4> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        {
            return false;
        }

        // Try to find a DX12-capable adapter
        for (UINT i = 0; ; ++i)
        {
            ComPtr<IDXGIAdapter1> adapter;
            const HRESULT hr = factory->EnumAdapters1(i, &adapter);
            if (hr == DXGI_ERROR_NOT_FOUND)
                break;
            if (FAILED(hr) || !adapter)
                return false;
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(adapter->GetDesc1(&desc)))
                continue;

            // Skip software adapters
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
            {
                continue;
            }

            // Check if adapter supports D3D12
            if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0,
                __uuidof(ID3D12Device), nullptr)))
            {
                return true;
            }
        }

        return false;
    }

    // =============================================================================
    // Constructor / Destructor
    // =============================================================================
    DX12Device::DX12Device()
    {
    }

    DX12Device::~DX12Device()
    {
        Shutdown();
    }

    // =============================================================================
    // Initialization
    // =============================================================================
    bool DX12Device::Initialize(const RHIDeviceDesc& desc)
    {
        m_deviceLost.store(false, std::memory_order_release);
        m_runtimeStatus.store(RHIDeviceRuntimeStatus::Ready,
                              std::memory_order_release);
        m_lastFaultNativeError.store(0, std::memory_order_release);
        m_lastFaultOperation.store(RHIDeviceFaultOperation::None,
                                   std::memory_order_release);
        m_faultSequence.store(0, std::memory_order_release);
        m_firstQueueFailure.store(0, std::memory_order_release);
        m_frameFenceValues.fill(0);
        m_nextFrameFenceValue = 1;
        m_frameIndex = 0;
        m_queueTimelineNextValues = {1, 1, 1};
        {
            std::lock_guard lock(m_deviceFaultMutex);
            m_deviceFaultMessage.clear();
        }
        RVX_RHI_INFO("Initializing DX12 Device...");

        if (desc.enableDebugLayer)
        {
            EnableDebugLayer(desc.enableGPUValidation);
            // Enable DRED for better crash diagnostics (must be before device creation)
            EnableDRED();
        }

        if (!CreateFactory(desc.enableDebugLayer))
        {
            return false;
        }

        if (!SelectAdapter(desc.preferredAdapterIndex,
                           desc.allowSoftwareAdapter))
        {
            return false;
        }

        if (!CreateDevice(desc.enableGPUValidation))
        {
            return false;
        }

        if (!CreateCommandQueues())
        {
            return false;
        }

        // Initialize descriptor heap manager
        m_descriptorHeapManager.Initialize(m_device.Get());

        // Initialize pipeline cache (PSO disk caching)
        m_pipelineCache.Initialize(this, "Cache/PipelineCache.bin");

        // Initialize command allocator pool
        m_allocatorPool.Initialize(this);

        // Create frame fence
        DX12_CHECK(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_frameFence)));
        for (uint32 queueIndex = 0;
             queueIndex < static_cast<uint32>(m_queueTimelineFences.size());
             ++queueIndex)
        {
            DX12_CHECK(m_device->CreateFence(
                0,
                D3D12_FENCE_FLAG_NONE,
                IID_PPV_ARGS(&m_queueTimelineFences[queueIndex])));
        }
        // A failed queue signal may reflect allocation pressure. Reserve
        // failure-only synchronization while no GPU work can be in flight.
        const HRESULT drainFenceResult = m_device->CreateFence(
            0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_failureDrainFence));
        if (FAILED(drainFenceResult) || !m_failureDrainFence)
        {
            m_lastFaultNativeError.store(static_cast<uint32>(drainFenceResult), std::memory_order_release);
            m_lastFaultOperation.store(RHIDeviceFaultOperation::DeviceCreation, std::memory_order_release);
            m_faultSequence.store(1, std::memory_order_release);
            m_runtimeStatus.store(RHIDeviceRuntimeStatus::FatalError, std::memory_order_release);
            RVX_RHI_ERROR("Could not reserve DX12 queue failure synchronization");
            return false;
        }
        m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!m_fenceEvent)
        {
            RVX_RHI_ERROR("Failed to create fence event");
            return false;
        }

        // Initialize D3D12 Memory Allocator
        #ifdef RVX_USE_D3D12MA
        D3D12MA::ALLOCATOR_DESC allocatorDesc = {};
        allocatorDesc.pDevice = m_device.Get();
        allocatorDesc.pAdapter = m_adapter.Get();
        allocatorDesc.Flags = D3D12MA::ALLOCATOR_FLAG_NONE;

        ComPtr<D3D12MA::Allocator> allocator;
        const HRESULT allocatorResult =
            D3D12MA::CreateAllocator(&allocatorDesc, allocator.GetAddressOf());
        if (SUCCEEDED(allocatorResult) && allocator)
        {
            m_memoryAllocator.Attach(allocator.Detach());
            RVX_RHI_INFO("DX12 resource allocator: D3D12MA");
        }
        else
        {
            RVX_RHI_WARN("DX12 resource allocator: committed (D3D12MA initialization failed: 0x{:08X})",
                         static_cast<uint32>(allocatorResult));
        }
        #else
        RVX_RHI_INFO("DX12 resource allocator: committed (D3D12MA disabled or unavailable)");
        #endif

        if (!InitializeCapabilities())
        {
            return false;
        }

        RVX_RHI_INFO("DX12 Device initialized successfully");
        RVX_RHI_INFO("  Adapter: {}", m_capabilities.adapterName);
        RVX_RHI_INFO("  VRAM: {} MB", m_capabilities.dedicatedVideoMemory / (1024 * 1024));

        return true;
    }

    void DX12Device::Shutdown()
    {
        if (m_device)
        {
            WaitIdle();
            // This runs once, after GPU completion and before the device is
            // released. A destructor's idempotent second Shutdown must not
            // overwrite the process exit evidence with "available=false".
            WriteDebugQueueExitReport();
        }

        if (m_fenceEvent)
        {
            CloseHandle(m_fenceEvent);
            m_fenceEvent = nullptr;
        }

        // Shutdown pipeline cache (saves to disk)
        m_pipelineCache.Shutdown();

        // Shutdown allocator pool
        m_allocatorPool.Shutdown();

        m_descriptorHeapManager.Shutdown();

        m_memoryAllocator.Reset();

        for (ComPtr<ID3D12Fence>& timelineFence : m_queueTimelineFences)
        {
            timelineFence.Reset();
        }
        m_failureDrainFence.Reset();
        m_frameFence.Reset();
        m_copyQueue.Reset();
        m_computeQueue.Reset();
        m_graphicsQueue.Reset();
        m_device.Reset();
        m_adapter.Reset();
        m_factory.Reset();

        RVX_RHI_INFO("DX12 Device shutdown complete");
    }

    void DX12Device::WriteDebugQueueExitReport()
    {
        char* reportPathValue = nullptr;
        size_t reportPathLength = 0;
        if (_dupenv_s(&reportPathValue, &reportPathLength,
                       "RVX_DX12_DEBUG_QUEUE_REPORT_PATH") != 0 ||
            reportPathValue == nullptr)
            return;
        const std::string reportPath(reportPathValue);
        std::free(reportPathValue);
        if (reportPath.empty()) return;

        const auto escapeJson = [](const std::string& value)
        {
            constexpr char hex[] = "0123456789abcdef";
            std::string escaped;
            for (const unsigned char c : value)
            {
                if (c == '"' || c == '\\') { escaped += '\\'; escaped += static_cast<char>(c); }
                else if (c < 0x20)
                {
                    escaped += "\\u00";
                    escaped += hex[c >> 4];
                    escaped += hex[c & 15];
                }
                else escaped += static_cast<char>(c);
            }
            return escaped;
        };
        bool available = false;
        bool readComplete = false;
        bool criticalMessagesVisible = false;
        uint64 messageCount = 0;
        uint64 retrievalMessageCount = 0;
        uint64 messageCountLimit = 0;
        uint64 discardedMessageCount = 0;
        uint64 deniedByStorageFilterCount = 0;
        uint64 allowedByStorageFilterCount = 0;
        uint64 warningCount = 0;
        uint64 errorCount = 0;
        uint64 corruptionCount = 0;
        uint64 exportedMessageCount = 0;
        std::ostringstream messages;
        std::ostringstream filters;
        if (m_device)
        {
            ComPtr<ID3D12InfoQueue> infoQueue;
            if (SUCCEEDED(m_device.As(&infoQueue)) && infoQueue)
            {
                available = true;
                const auto writeFilter = [&](bool retrieval)
                {
                    SIZE_T size = 0;
                    HRESULT result = retrieval ? infoQueue->GetRetrievalFilter(nullptr, &size)
                                               : infoQueue->GetStorageFilter(nullptr, &size);
                    if (FAILED(result) || size < sizeof(D3D12_INFO_QUEUE_FILTER)) return false;
                    std::vector<uint8> bytes(size);
                    auto* filter = reinterpret_cast<D3D12_INFO_QUEUE_FILTER*>(bytes.data());
                    result = retrieval ? infoQueue->GetRetrievalFilter(filter, &size)
                                       : infoQueue->GetStorageFilter(filter, &size);
                    if (FAILED(result)) return false;
                    if (!filters.str().empty()) filters << ",\n  ";
                    const auto list = [&](const char* label, const auto* values, UINT count)
                    {
                        filters << "\"" << label << "\":[";
                        for (UINT i = 0; i < count; ++i)
                        {
                            if (i) filters << ',';
                            filters << static_cast<uint32>(values[i]);
                        }
                        filters << ']';
                    };
                    filters << "\"" << (retrieval ? "retrievalFilter" : "storageFilter") << "\":{";
                    for (uint32 side = 0; side < 2; ++side)
                    {
                        if (side) filters << ',';
                        filters << "\"" << (side ? "deny" : "allow") << "\":{";
                        const auto& desc = side ? filter->DenyList : filter->AllowList;
                        list("categories", desc.pCategoryList, desc.NumCategories); filters << ',';
                        list("severities", desc.pSeverityList, desc.NumSeverities); filters << ',';
                        list("ids", desc.pIDList, desc.NumIDs); filters << '}';
                    }
                    filters << "}";
                    return true;
                };
                const bool storageFilterRead = writeFilter(false);
                const bool retrievalFilterRead = writeFilter(true);
                criticalMessagesVisible = AreCriticalDX12MessagesVisible(*infoQueue.Get(), false) &&
                    AreCriticalDX12MessagesVisible(*infoQueue.Get(), true);
                messageCount = infoQueue->GetNumStoredMessages();
                retrievalMessageCount = infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter();
                messageCountLimit = infoQueue->GetMessageCountLimit();
                discardedMessageCount = infoQueue->GetNumMessagesDiscardedByMessageCountLimit();
                deniedByStorageFilterCount = infoQueue->GetNumMessagesDeniedByStorageFilter();
                allowedByStorageFilterCount = infoQueue->GetNumMessagesAllowedByStorageFilter();
                readComplete = discardedMessageCount == 0 &&
                    storageFilterRead && retrievalFilterRead &&
                    criticalMessagesVisible && retrievalMessageCount == messageCount;
                for (UINT64 index = 0; index < retrievalMessageCount; ++index)
                {
                    SIZE_T messageSize = 0;
                    if (FAILED(infoQueue->GetMessage(index, nullptr, &messageSize)) ||
                        messageSize < sizeof(D3D12_MESSAGE))
                    {
                        readComplete = false;
                        continue;
                    }
                    std::vector<uint8> bytes(messageSize);
                    auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
                    if (FAILED(infoQueue->GetMessage(index, message, &messageSize)) ||
                        (message->DescriptionByteLength != 0 && message->pDescription == nullptr))
                    {
                        readComplete = false;
                        continue;
                    }
                    warningCount += message->Severity == D3D12_MESSAGE_SEVERITY_WARNING;
                    errorCount += message->Severity == D3D12_MESSAGE_SEVERITY_ERROR;
                    corruptionCount += message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION;
                    std::string description = message->pDescription
                        ? std::string(message->pDescription, message->DescriptionByteLength) : std::string{};
                    while (!description.empty() && description.back() == '\0') description.pop_back();
                    if (exportedMessageCount++ != 0) messages << ",\n";
                    messages << "    {\"index\":" << index
                             << ",\"id\":" << static_cast<uint32>(message->ID)
                             << ",\"category\":" << static_cast<uint32>(message->Category)
                             << ",\"severity\":" << static_cast<uint32>(message->Severity)
                             << ",\"description\":\"" << escapeJson(description) << "\"}";
                    if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
                        message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION)
                        RVX_RHI_ERROR("DX12 debug queue: {}", description);
                }
                // Do not clear the queue: this report is evidence, not an acknowledgement.
                readComplete = readComplete && exportedMessageCount == retrievalMessageCount &&
                    infoQueue->GetNumStoredMessages() == messageCount &&
                    infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter() == retrievalMessageCount &&
                    infoQueue->GetNumMessagesDiscardedByMessageCountLimit() == discardedMessageCount &&
                    infoQueue->GetNumMessagesDeniedByStorageFilter() == deniedByStorageFilterCount;
            }
        }

        std::ofstream output(reportPath, std::ios::out | std::ios::trunc);
        if (output)
        {
            output << "{\n  \"schema\": \"RVX.DX12DebugQueue\",\n"
                   << "  \"schemaVersion\": 1,\n"
                   << "  \"debugLayerEnabled\": " << (m_debugLayerEnabled ? "true" : "false") << ",\n"
                   << "  \"available\": " << (available ? "true" : "false") << ",\n"
                   << "  \"readComplete\": " << (readComplete ? "true" : "false") << ",\n"
                   << "  \"coverage\": \"warning-error-corruption\",\n"
                   << "  \"criticalMessagesVisible\": " << (criticalMessagesVisible ? "true" : "false") << ",\n"
                   << "  \"messageCount\": " << messageCount << ",\n"
                   << "  \"retrievalMessageCount\": " << retrievalMessageCount << ",\n"
                   << "  \"messageCountLimit\": " << messageCountLimit << ",\n"
                   << "  \"discardedMessageCount\": " << discardedMessageCount << ",\n"
                   << "  \"deniedByStorageFilterCount\": " << deniedByStorageFilterCount << ",\n"
                   << "  \"allowedByStorageFilterCount\": " << allowedByStorageFilterCount << ",\n"
                   << "  \"warningCount\": " << warningCount << ",\n"
                   << "  \"errorCount\": " << errorCount << ",\n"
                   << "  \"corruptionCount\": " << corruptionCount << ",\n"
                   << "  \"messages\": [\n" << messages.str() << "\n  ],\n"
                   << "  " << (filters.str().empty() ? "\"filtersUnavailable\":true" : filters.str()) << ",\n"
                   << "  \"passed\": "
                   << ((m_debugLayerEnabled && available && readComplete &&
                        errorCount == 0 && corruptionCount == 0) ? "true" : "false")
                   << "\n}\n";
            output.flush();
        }
        if (!output) RVX_RHI_ERROR("Failed to write DX12 debug queue report: {}", reportPath);
        RVX_RHI_INFO(
            "RVX_DX12_DEBUG_QUEUE_SUMMARY debugLayerEnabled={} available={} readComplete={} messageCount={} errorCount={} corruptionCount={} reportWritten={} limit={} discarded={} denied={} warnings={}",
            m_debugLayerEnabled, available, readComplete, messageCount, errorCount, corruptionCount,
            static_cast<bool>(output), messageCountLimit, discardedMessageCount, deniedByStorageFilterCount, warningCount);
    }

    RHINativeValidationDiagnostics DX12Device::GetNativeValidationDiagnostics() const
    {
        RHINativeValidationDiagnostics diagnostics;
        diagnostics.enabled = m_debugLayerEnabled;
        ComPtr<ID3D12InfoQueue> infoQueue;
        if (!m_device || FAILED(m_device.As(&infoQueue)) || !infoQueue)
        {
            diagnostics.readComplete = false;
            return diagnostics;
        }
        diagnostics.available = true;
        diagnostics.messageCount = infoQueue->GetNumStoredMessages();
        const UINT64 retrievalCount = infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter();
        diagnostics.readComplete =
            infoQueue->GetNumMessagesDiscardedByMessageCountLimit() == 0 &&
            AreCriticalDX12MessagesVisible(*infoQueue.Get(), false) &&
            AreCriticalDX12MessagesVisible(*infoQueue.Get(), true) &&
            retrievalCount == diagnostics.messageCount;
        for (UINT64 index = 0; index < retrievalCount; ++index)
        {
            SIZE_T messageSize = 0;
            if (FAILED(infoQueue->GetMessage(index, nullptr, &messageSize)) ||
                messageSize < sizeof(D3D12_MESSAGE))
            {
                diagnostics.readComplete = false;
                continue;
            }
            std::vector<uint8> bytes(messageSize);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            if (FAILED(infoQueue->GetMessage(index, message, &messageSize)))
            {
                diagnostics.readComplete = false;
                continue;
            }
            switch (message->Severity)
            {
                case D3D12_MESSAGE_SEVERITY_WARNING: ++diagnostics.warningCount; break;
                case D3D12_MESSAGE_SEVERITY_ERROR: ++diagnostics.errorCount; break;
                case D3D12_MESSAGE_SEVERITY_CORRUPTION: ++diagnostics.corruptionCount; break;
                default: break;
            }
        }
        diagnostics.readComplete = diagnostics.readComplete &&
            infoQueue->GetNumStoredMessages() == diagnostics.messageCount &&
            infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter() == retrievalCount &&
            infoQueue->GetNumMessagesDiscardedByMessageCountLimit() == 0 &&
            AreCriticalDX12MessagesVisible(*infoQueue.Get(), false) &&
            AreCriticalDX12MessagesVisible(*infoQueue.Get(), true);
        return diagnostics;
    }

    // =============================================================================
    // Device Lost Handling
    // =============================================================================
    HRESULT DX12Device::GetDeviceRemovedReason() const
    {
        if (m_device)
        {
            return m_device->GetDeviceRemovedReason();
        }
        return S_OK;
    }

    RHIDeviceRuntimeStatus DX12Device::QueryRuntimeStatus() const noexcept
    {
        const RHIDeviceRuntimeStatus published =
            m_runtimeStatus.load(std::memory_order_acquire);
        if (published != RHIDeviceRuntimeStatus::Ready)
        {
            return published;
        }
        if (m_device)
        {
            const HRESULT reason = m_device->GetDeviceRemovedReason();
            if (FAILED(reason))
            {
                const_cast<DX12Device*>(this)->HandleDeviceLost(
                    reason,
                    RHIDeviceFaultOperation::Context);
                return m_runtimeStatus.load(std::memory_order_acquire);
            }
        }
        return RHIDeviceRuntimeStatus::Ready;
    }

    RHIDeviceFault DX12Device::GetLastDeviceFault() const
    {
        RHIDeviceFault fault;
        fault.status = QueryRuntimeStatus();
        fault.operation =
            m_lastFaultOperation.load(std::memory_order_acquire);
        fault.backend = RHIBackendType::DX12;
        fault.nativeError =
            m_lastFaultNativeError.load(std::memory_order_acquire);
        fault.sequence = m_faultSequence.load(std::memory_order_acquire);
        {
            std::lock_guard lock(m_deviceFaultMutex);
            fault.message = m_deviceFaultMessage;
        }
        if (fault.IsFailure() && fault.nativeError == 0 && m_device)
        {
            fault.nativeError = static_cast<uint32>(
                m_device->GetDeviceRemovedReason());
        }
        return fault;
    }

    bool DX12Device::ClaimTerminalFault() noexcept
    {
        uint64 expected = 0;
        if (m_faultSequence.compare_exchange_strong(expected, 1, std::memory_order_acq_rel))
        {
            return true;
        }

        // Another thread is filling the first fault. It publishes the status
        // before doing any logging, DRED work or calling a client callback.
        while (m_runtimeStatus.load(std::memory_order_acquire) == RHIDeviceRuntimeStatus::Ready)
        {
            SwitchToThread();
        }
        return false;
    }

    std::unique_lock<std::mutex> DX12Device::LockReadyQueue()
    {
        // A device-lost callback may re-enter after status publication.
        if (m_runtimeStatus.load(std::memory_order_acquire) != RHIDeviceRuntimeStatus::Ready)
        {
            return {};
        }
        std::unique_lock lock(m_queueSubmissionMutex);
        if (m_runtimeStatus.load(std::memory_order_acquire) != RHIDeviceRuntimeStatus::Ready)
        {
            return {};
        }
        return lock;
    }

    void DX12Device::SettleQueueFailureLocked(HRESULT reason, RHIDeviceFaultOperation operation) noexcept
    {
        if (m_firstQueueFailure.load(std::memory_order_relaxed) == 0)
        {
            const uint64 first = (static_cast<uint64>(operation) << 32u) | static_cast<uint32>(reason);
            m_firstQueueFailure.store(first, std::memory_order_release);
        }
        const auto removed = [this, operation]() noexcept
        {
            const HRESULT native = GetDeviceRemovedReason();
            if (FAILED(native))
            {
                HandleDeviceLost(native, operation);
                return true;
            }
            return m_runtimeStatus.load(std::memory_order_acquire) != RHIDeviceRuntimeStatus::Ready;
        };

        // An unsuccessful queue call does not prove device removal. A terminal
        // status would let callers discard the prefix and older generations.
        // Never use the failed user fence or the shared frame timeline as proof.
        ID3D12CommandQueue* const queues[]{
            m_graphicsQueue.Get(), m_computeQueue.Get(), m_copyQueue.Get()};
        for (size_t i = 0; i < std::size(queues); ++i)
        {
            ID3D12CommandQueue* const queue = queues[i];
            if (!queue || std::find(queues, queues + i, queue) != queues + i)
            {
                continue;
            }

            const uint64 target = i + 1;
            bool signaled = false;
            for (;;)
            {
                if (removed())
                {
                    return;
                }
                if (!signaled)
                {
                    signaled = SUCCEEDED(ExecuteQueueStep(
                        DX12QueueStep::FailureDrainSignal, queue, m_failureDrainFence.Get(), target));
                }
                // This fence is used once per device and strictly in order.
                // UINT64_MAX is the removal sentinel, never successful retirement.
                if (signaled && m_failureDrainFence->GetCompletedValue() == target)
                {
                    break;
                }
                // A failing wait or elapsed timeout cannot transfer ownership.
                // Keep the original HRESULT and retry without allocating events.
                Sleep(1);
            }
        }
        if (removed() || !ClaimTerminalFault())
        {
            return;
        }
        m_lastFaultNativeError.store(static_cast<uint32>(reason), std::memory_order_release);
        m_lastFaultOperation.store(operation, std::memory_order_release);
        try
        {
            std::lock_guard lock(m_deviceFaultMutex);
            m_deviceFaultMessage =
                "DX12 queue operation failed. All accepted GPU work drained before shutdown.";
        }
        catch (...)
        {
            // The first HRESULT remains available even on allocation failure.
        }
        m_runtimeStatus.store(RHIDeviceRuntimeStatus::FatalError, std::memory_order_release);
    }

    void DX12Device::HandleDeviceLost(
        HRESULT reason,
        RHIDeviceFaultOperation operation) noexcept
    {
        if (!ClaimTerminalFault())
        {
            return;
        }
        m_deviceLost.store(true, std::memory_order_release);

        // Get detailed reason if available
        HRESULT effectiveReason = reason;
        if (m_device)
        {
            const HRESULT removedReason = m_device->GetDeviceRemovedReason();
            if (FAILED(removedReason))
            {
                effectiveReason = removedReason;
            }
        }

        m_lastFaultNativeError.store(static_cast<uint32>(effectiveReason),
                                     std::memory_order_release);
        m_lastFaultOperation.store(operation, std::memory_order_release);
        try
        {
            std::lock_guard lock(m_deviceFaultMutex);
            m_deviceFaultMessage =
                "DX12 device removed; DRED breadcrumbs and page-fault data were captured in the RHI log";
        }
        catch (...)
        {
            // Numeric evidence remains authoritative if diagnostic allocation
            // fails while publishing a terminal device state.
        }
        m_runtimeStatus.store(RHIDeviceRuntimeStatus::DeviceLost,
                              std::memory_order_release);

        try
        {
            RVX_RHI_ERROR("=== Device Lost Detected ===");
            RVX_RHI_ERROR("Reason HRESULT: 0x{:08X}",
                          static_cast<uint32>(reason));
            RVX_RHI_ERROR("Device Removed Reason: 0x{:08X}",
                          static_cast<uint32>(effectiveReason));
            switch (effectiveReason)
            {
            case DXGI_ERROR_DEVICE_HUNG:
                RVX_RHI_ERROR("  -> DXGI_ERROR_DEVICE_HUNG: GPU execution timed out");
                break;
            case DXGI_ERROR_DEVICE_REMOVED:
                RVX_RHI_ERROR("  -> DXGI_ERROR_DEVICE_REMOVED: device or driver was removed");
                break;
            case DXGI_ERROR_DEVICE_RESET:
                RVX_RHI_ERROR("  -> DXGI_ERROR_DEVICE_RESET: GPU reset after invalid work");
                break;
            case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
                RVX_RHI_ERROR("  -> DXGI_ERROR_DRIVER_INTERNAL_ERROR: driver failure");
                break;
            case DXGI_ERROR_INVALID_CALL:
                RVX_RHI_ERROR("  -> DXGI_ERROR_INVALID_CALL: invalid API usage");
                break;
            default:
                RVX_RHI_ERROR("  -> Unclassified device-removal reason");
                break;
            }
            LogDREDInfo();
        }
        catch (...)
        {
            // Logging and DRED capture are best effort after the owned fault
            // value has been release-published.
        }

        // Invoke user callback
        if (m_deviceLostCallback)
        {
            try
            {
                m_deviceLostCallback(effectiveReason);
            }
            catch (...)
            {
                // A diagnostic callback may not escape a backend failure path.
            }
        }
    }

    void DX12Device::EnableDRED()
    {
        // DRED (Device Removed Extended Data) provides detailed GPU crash information
        // Requires Windows 10 1903+ and appropriate SDK
        ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dredSettings;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dredSettings))))
        {
            // Enable auto-breadcrumbs to track GPU progress
            dredSettings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            // Enable page fault reporting
            dredSettings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            RVX_RHI_INFO("DRED (Device Removed Extended Data) enabled");
        }
        else
        {
            RVX_RHI_DEBUG("DRED not available (requires Windows 10 1903+)");
        }
    }

    void DX12Device::LogDREDInfo()
    {
        if (!m_device)
            return;

        ComPtr<ID3D12DeviceRemovedExtendedData> dred;
        if (FAILED(m_device->QueryInterface(IID_PPV_ARGS(&dred))))
        {
            RVX_RHI_DEBUG("DRED interface not available");
            return;
        }

        // Get auto-breadcrumb data
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT breadcrumbs = {};
        if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&breadcrumbs)))
        {
            RVX_RHI_ERROR("=== DRED Auto-Breadcrumbs ===");
            const D3D12_AUTO_BREADCRUMB_NODE* node = breadcrumbs.pHeadAutoBreadcrumbNode;
            while (node)
            {
                if (node->pCommandListDebugNameW)
                {
                    char name[256];
                    WideCharToMultiByte(CP_UTF8, 0, node->pCommandListDebugNameW, -1, name, sizeof(name), nullptr, nullptr);
                    RVX_RHI_ERROR("  CommandList: {}", name);
                }

                if (node->pCommandQueueDebugNameW)
                {
                    char name[256];
                    WideCharToMultiByte(CP_UTF8, 0, node->pCommandQueueDebugNameW, -1, name, sizeof(name), nullptr, nullptr);
                    RVX_RHI_ERROR("  CommandQueue: {}", name);
                }

                // Log breadcrumb operations
                if (node->pLastBreadcrumbValue && node->pCommandHistory && node->BreadcrumbCount > 0)
                {
                    uint32 lastCompleted = *node->pLastBreadcrumbValue;
                    RVX_RHI_ERROR("  Last completed breadcrumb: {}/{}", lastCompleted, node->BreadcrumbCount);
                    
                    // Log operations around the crash point
                    uint32 start = (lastCompleted > 3) ? lastCompleted - 3 : 0;
                    uint32 end = std::min(lastCompleted + 3, node->BreadcrumbCount);
                    for (uint32 i = start; i < end; ++i)
                    {
                        const char* opName = "Unknown";
                        switch (node->pCommandHistory[i])
                        {
                            case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: opName = "SetMarker"; break;
                            case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: opName = "BeginEvent"; break;
                            case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: opName = "EndEvent"; break;
                            case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: opName = "DrawInstanced"; break;
                            case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: opName = "DrawIndexedInstanced"; break;
                            case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: opName = "Dispatch"; break;
                            case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: opName = "CopyBufferRegion"; break;
                            case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: opName = "CopyTextureRegion"; break;
                            case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: opName = "ResolveSubresource"; break;
                            case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: opName = "ClearRTV"; break;
                            case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: opName = "ClearDSV"; break;
                            case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: opName = "ResourceBarrier"; break;
                            case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: opName = "ExecuteIndirect"; break;
                            default: break;
                        }
                        const char* marker = (i == lastCompleted) ? " <-- LAST COMPLETED" : "";
                        RVX_RHI_ERROR("    [{}] {}{}", i, opName, marker);
                    }
                }

                node = node->pNext;
            }
        }

        // Get page fault data
        D3D12_DRED_PAGE_FAULT_OUTPUT pageFault = {};
        if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&pageFault)))
        {
            if (pageFault.PageFaultVA != 0)
            {
                RVX_RHI_ERROR("=== DRED Page Fault ===");
                RVX_RHI_ERROR("  Faulting VA: 0x{:016X}", pageFault.PageFaultVA);

                // Log allocations that existed at the faulting address
                const D3D12_DRED_ALLOCATION_NODE* allocNode = pageFault.pHeadExistingAllocationNode;
                if (allocNode)
                {
                    RVX_RHI_ERROR("  Existing allocations at address:");
                    while (allocNode)
                    {
                        if (allocNode->ObjectNameW)
                        {
                            char name[256];
                            WideCharToMultiByte(CP_UTF8, 0, allocNode->ObjectNameW, -1, name, sizeof(name), nullptr, nullptr);
                            RVX_RHI_ERROR("    - {}", name);
                        }
                        allocNode = allocNode->pNext;
                    }
                }

                // Log recently freed allocations
                allocNode = pageFault.pHeadRecentFreedAllocationNode;
                if (allocNode)
                {
                    RVX_RHI_ERROR("  Recently freed allocations:");
                    while (allocNode)
                    {
                        if (allocNode->ObjectNameW)
                        {
                            char name[256];
                            WideCharToMultiByte(CP_UTF8, 0, allocNode->ObjectNameW, -1, name, sizeof(name), nullptr, nullptr);
                            RVX_RHI_ERROR("    - {}", name);
                        }
                        allocNode = allocNode->pNext;
                    }
                }
            }
        }
    }

    // =============================================================================
    // Debug Layer
    // =============================================================================
    void DX12Device::EnableDebugLayer(bool enableGPUValidation)
    {
        ComPtr<ID3D12Debug> debugController;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugController))))
        {
            debugController->EnableDebugLayer();
            m_debugLayerEnabled = true;
            RVX_RHI_INFO("DX12 Debug Layer enabled");

            if (enableGPUValidation)
            {
                ComPtr<ID3D12Debug1> debugController1;
                if (SUCCEEDED(debugController.As(&debugController1)))
                {
                    debugController1->SetEnableGPUBasedValidation(TRUE);
                    RVX_RHI_INFO("DX12 GPU-based validation enabled");
                }
            }
        }
        else
        {
            RVX_RHI_WARN("Failed to enable DX12 Debug Layer");
        }
    }

    // =============================================================================
    // Root Signature Cache
    // =============================================================================
    ComPtr<ID3D12RootSignature> DX12Device::GetOrCreateRootSignature(
        const RootSignatureCacheKey& key,
        const std::function<ComPtr<ID3D12RootSignature>()>& createFunc)
    {
        std::lock_guard<std::mutex> lock(m_rootSignatureCacheMutex);
        
        auto it = m_rootSignatureCache.find(key);
        if (it != m_rootSignatureCache.end())
        {
            RVX_RHI_DEBUG("Root Signature cache hit");
            return it->second;
        }
        
        // Create new root signature
        RVX_RHI_DEBUG("Root Signature cache miss, creating new");
        ComPtr<ID3D12RootSignature> rootSig = createFunc();
        if (rootSig)
        {
            m_rootSignatureCache[key] = rootSig;
        }
        return rootSig;
    }

    RootSignatureCacheKey DX12Device::BuildRootSignatureKey(const RHIPipelineLayoutDesc& desc)
    {
        RootSignatureCacheKey key;
        key.pushConstantSize = desc.pushConstantSize;
        key.setCount = static_cast<uint32>(desc.setLayouts.size());
        
        for (uint32 setIndex = 0; setIndex < desc.setLayouts.size(); ++setIndex)
        {
            auto* layout = desc.setLayouts[setIndex];
            if (!layout)
                continue;
            
            // Access the entries through the layout
            // We need to cast to DX12DescriptorSetLayout to get entries
            // For now, use a simple approach: store setIndex as marker
            key.bindings.push_back({setIndex, 0xFF});
        }
        
        return key;
    }

    // =============================================================================
    // Factory Creation
    // =============================================================================
    bool DX12Device::CreateFactory(bool enableDebugLayer)
    {
        UINT dxgiFlags = 0;
        if (enableDebugLayer)
        {
            dxgiFlags |= DXGI_CREATE_FACTORY_DEBUG;
        }

        if (FAILED(CreateDXGIFactory2(dxgiFlags, IID_PPV_ARGS(&m_factory))))
        {
            RVX_RHI_ERROR("Failed to create DXGI Factory");
            return false;
        }

        return true;
    }

    // =============================================================================
    // Adapter Selection
    // =============================================================================
    bool DX12Device::SelectAdapter(uint32 preferredIndex,
                                   bool allowSoftwareAdapter)
    {
        // Enumerate adapters and select the best one
        std::vector<ComPtr<IDXGIAdapter4>> adapters;

        for (UINT i = 0; ; ++i)
        {
            ComPtr<IDXGIAdapter1> adapter;
            const HRESULT enumeration = m_factory->EnumAdapterByGpuPreference(
                i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
            if (enumeration == DXGI_ERROR_NOT_FOUND)
                break;
            if (FAILED(enumeration) || !adapter)
            {
                RVX_RHI_ERROR("DX12 adapter {} enumeration failed (0x{:08X})", i,
                              static_cast<uint32>(enumeration));
                return false;
            }
            DXGI_ADAPTER_DESC1 desc{};
            const HRESULT description = adapter->GetDesc1(&desc);
            if (FAILED(description))
            {
                RVX_RHI_WARN("DX12 adapter {} GetDesc1 failed (0x{:08X})", i,
                             static_cast<uint32>(description));
                continue;
            }

            // Production defaults to hardware-only. Hosted validation may
            // explicitly permit a software adapter such as WARP.
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                !allowSoftwareAdapter)
            {
                continue;
            }

            char name[512]{};
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);
            // A capability-only probe normally returns S_FALSE on success.
            const HRESULT probe = D3D12CreateDevice(
                adapter.Get(), D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), nullptr);
            if (FAILED(probe))
            {
                RVX_RHI_WARN("DX12 adapter {} '{}' (PCI {:04X}:{:04X}, LUID {:08X}:{:08X}) "
                             "D3D12CreateDevice FL12_0 probe failed (0x{:08X})",
                             i, name, desc.VendorId, desc.DeviceId, static_cast<uint32>(desc.AdapterLuid.HighPart),
                             desc.AdapterLuid.LowPart, static_cast<uint32>(probe));
                continue;
            }
            ComPtr<IDXGIAdapter4> adapter4;
            const HRESULT query = adapter.As(&adapter4);
            if (FAILED(query) || !adapter4)
            {
                RVX_RHI_WARN("DX12 adapter {} '{}' requires IDXGIAdapter4 (0x{:08X})",
                             i, name, static_cast<uint32>(query));
                continue;
            }
            RVX_RHI_DEBUG("Found GPU {}: {} (VRAM: {} MB)",
                          adapters.size(), name, desc.DedicatedVideoMemory / (1024 * 1024));
            adapters.push_back(std::move(adapter4));
        }

        if (adapters.empty() && allowSoftwareAdapter)
        {
            ComPtr<IDXGIAdapter4> warpAdapter;
            if (SUCCEEDED(m_factory->EnumWarpAdapter(
                    IID_PPV_ARGS(&warpAdapter))) && warpAdapter &&
                SUCCEEDED(D3D12CreateDevice(
                    warpAdapter.Get(),
                    D3D_FEATURE_LEVEL_12_0,
                    __uuidof(ID3D12Device),
                    nullptr)))
            {
                adapters.push_back(std::move(warpAdapter));
                RVX_RHI_INFO(
                    "Using explicitly permitted WARP software adapter");
            }
        }

        if (adapters.empty())
        {
            RVX_RHI_ERROR("No suitable GPU found");
            return false;
        }

        // Select adapter
        uint32 selectedIndex = 0;
        if (preferredIndex > 0 && preferredIndex < adapters.size())
        {
            selectedIndex = preferredIndex;
        }

        m_adapter = adapters[selectedIndex];

        DXGI_ADAPTER_DESC1 selectedDesc{};
        const HRESULT selected = m_adapter->GetDesc1(&selectedDesc);
        if (FAILED(selected))
        {
            RVX_RHI_ERROR("DX12 selected adapter GetDesc1 failed (0x{:08X})", static_cast<uint32>(selected));
            return false;
        }

        char name[512]{};
        WideCharToMultiByte(CP_UTF8, 0, selectedDesc.Description, -1, name, sizeof(name), nullptr, nullptr);
        RVX_RHI_INFO("Selected GPU: {}", name);

        return true;
    }

    // =============================================================================
    // Device Creation
    // =============================================================================
    bool DX12Device::CreateDevice(bool enableGPUValidation)
    {
        (void)enableGPUValidation;  // GPU validation is configured in EnableDebugLayer

        // Try to create device with highest feature level first
        D3D_FEATURE_LEVEL featureLevels[] =
        {
            D3D_FEATURE_LEVEL_12_2,
            D3D_FEATURE_LEVEL_12_1,
            D3D_FEATURE_LEVEL_12_0,
        };

        HRESULT lastError = E_FAIL;
        for (auto featureLevel : featureLevels)
        {
            ComPtr<ID3D12Device> candidate;
            const HRESULT creation = D3D12CreateDevice(m_adapter.Get(), featureLevel, IID_PPV_ARGS(&candidate));
            if (SUCCEEDED(creation) && candidate)
            {
                m_device = std::move(candidate);
                RVX_RHI_INFO("Created D3D12 device with feature level: 0x{:X}", static_cast<int>(featureLevel));
                return true;
            }
            lastError = FAILED(creation) ? creation : E_POINTER;
            RVX_RHI_DEBUG("D3D12CreateDevice for feature level 0x{:X} failed (0x{:08X})",
                          static_cast<uint32>(featureLevel), static_cast<uint32>(lastError));
        }

        RVX_RHI_ERROR("Failed to create D3D12 device through FL12_0 (0x{:08X})", static_cast<uint32>(lastError));
        return false;
    }

    // =============================================================================
    // Command Queue Creation
    // =============================================================================
    bool DX12Device::CreateCommandQueues()
    {
        // Graphics Queue
        D3D12_COMMAND_QUEUE_DESC graphicsQueueDesc = {};
        graphicsQueueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        graphicsQueueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        graphicsQueueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        graphicsQueueDesc.NodeMask = 0;

        if (FAILED(m_device->CreateCommandQueue(&graphicsQueueDesc, IID_PPV_ARGS(&m_graphicsQueue))))
        {
            RVX_RHI_ERROR("Failed to create graphics command queue");
            return false;
        }

        // Compute Queue
        D3D12_COMMAND_QUEUE_DESC computeQueueDesc = {};
        computeQueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        computeQueueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        computeQueueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        computeQueueDesc.NodeMask = 0;

        if (FAILED(m_device->CreateCommandQueue(&computeQueueDesc, IID_PPV_ARGS(&m_computeQueue))))
        {
            RVX_RHI_ERROR("Failed to create compute command queue");
            return false;
        }

        // Copy Queue
        D3D12_COMMAND_QUEUE_DESC copyQueueDesc = {};
        copyQueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        copyQueueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        copyQueueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        copyQueueDesc.NodeMask = 0;

        if (FAILED(m_device->CreateCommandQueue(&copyQueueDesc, IID_PPV_ARGS(&m_copyQueue))))
        {
            RVX_RHI_ERROR("Failed to create copy command queue");
            return false;
        }

        RVX_RHI_DEBUG("Command queues created (Graphics, Compute, Copy)");
        return true;
    }

    ID3D12CommandQueue* DX12Device::GetQueue(RHICommandQueueType type) const
    {
        switch (type)
        {
            case RHICommandQueueType::Graphics: return m_graphicsQueue.Get();
            case RHICommandQueueType::Compute:  return m_computeQueue.Get();
            case RHICommandQueueType::Copy:     return m_copyQueue.Get();
            default: return m_graphicsQueue.Get();
        }
    }

    ID3D12CommandSignature* DX12Device::GetCommandSignature(
        const RHIIndirectCommandLayout& layout)
    {
        const DX12IndirectValidationResult layoutValidation =
            ValidateDX12IndirectCommandLayout(layout);
        if (!layoutValidation)
        {
            RVX_RHI_ERROR("DX12 command signature rejected: {}",
                          layoutValidation.message);
            return nullptr;
        }

        D3D12_INDIRECT_ARGUMENT_TYPE argumentType =
            D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
        switch (layout.semantic)
        {
            case RHIIndirectCommandSemantic::Draw:
                argumentType = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
                break;
            case RHIIndirectCommandSemantic::DrawIndexed:
                argumentType = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
                break;
            case RHIIndirectCommandSemantic::Dispatch:
                argumentType = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
                break;
            default:
                RVX_RHI_ERROR("DX12 command signature rejected: invalid semantic layout");
                return nullptr;
        }
        std::lock_guard<std::mutex> lock(m_commandSignatureMutex);
        const auto cached = m_commandSignatures.find(layout);
        if (cached != m_commandSignatures.end())
        {
            return cached->second.Get();
        }

        D3D12_INDIRECT_ARGUMENT_DESC argument = {};
        argument.Type = argumentType;
        D3D12_COMMAND_SIGNATURE_DESC desc = {};
        desc.ByteStride = layout.commandStride;
        desc.NumArgumentDescs = 1;
        desc.pArgumentDescs = &argument;

        ComPtr<ID3D12CommandSignature> signature;
        const HRESULT result = m_device->CreateCommandSignature(
            &desc, nullptr, IID_PPV_ARGS(&signature));
        if (FAILED(result))
        {
            RVX_RHI_ERROR("DX12 command signature creation failed (semantic {}, stride {}, HRESULT {:#x})",
                          static_cast<uint32>(layout.semantic),
                          layout.commandStride,
                          static_cast<uint32>(result));
            return nullptr;
        }

        auto [inserted, wasInserted] =
            m_commandSignatures.emplace(layout, std::move(signature));
        (void)wasInserted;
        return inserted->second.Get();
    }

    // =============================================================================
    // Capabilities
    // =============================================================================
    bool DX12Device::InitializeCapabilities()
    {
        m_capabilities.backendType = RHIBackendType::DX12;

        DXGI_ADAPTER_DESC1 adapterDesc;
        m_adapter->GetDesc1(&adapterDesc);

        char name[256];
        WideCharToMultiByte(CP_UTF8, 0, adapterDesc.Description, -1, name, sizeof(name), nullptr, nullptr);
        m_capabilities.adapterName = name;
        m_capabilities.dedicatedVideoMemory = adapterDesc.DedicatedVideoMemory;

        // CheckInterfaceSupport queries the selected adapter rather than the
        // process default.  The returned LARGE_INTEGER is the documented
        // DXGI four-part driver version, not a D3D feature-level value.
        m_capabilities.driverVersion.clear();
        LARGE_INTEGER driverVersion = {};
        const HRESULT driverVersionResult = m_adapter->CheckInterfaceSupport(
            __uuidof(IDXGIDevice), &driverVersion);
        if (SUCCEEDED(driverVersionResult) && driverVersion.QuadPart != 0)
        {
            m_capabilities.driverVersion =
                FormatDX12DriverVersion(driverVersion);
        }
        else if (FAILED(driverVersionResult))
        {
            RVX_RHI_WARN(
                "DX12 adapter '{}' driver version query failed (HRESULT {:#x}); omitting driver identity",
                m_capabilities.adapterName,
                static_cast<uint32>(driverVersionResult));
        }
        else
        {
            RVX_RHI_WARN(
                "DX12 adapter '{}' driver version query returned zero; omitting driver identity",
                m_capabilities.adapterName);
        }

        // This baseline query defines the binding tier used by several reported
        // capabilities. Continuing after a failure would mistake the zeroed
        // structure for an authoritative Tier 0 result, so fail device creation
        // closed instead.
        D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
        const HRESULT optionsResult = m_device->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
        if (FAILED(optionsResult))
        {
            RVX_RHI_ERROR("DX12 baseline feature query failed (HRESULT {:#x}); refusing to report unknown capabilities",
                          static_cast<uint32>(optionsResult));
            return false;
        }

        m_capabilities.dx12.resourceBindingTier = static_cast<uint32>(options.ResourceBindingTier);
        if (options.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2)
        {
            auto& limits = m_capabilities.dx12;
            limits.maxResourceDescriptors = DX12DescriptorHeapManager::SHADER_VISIBLE_CBV_SRV_UAV_DESCRIPTORS;
            limits.maxSamplers = DX12DescriptorHeapManager::SHADER_VISIBLE_SAMPLER_DESCRIPTORS;
            limits.maxUnorderedAccessViews = options.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_2
                ? D3D12_UAV_SLOT_COUNT : limits.maxResourceDescriptors;
            // Keep scalar root bindings within the Tier 2 baseline on every tier.
            limits.maxUniformBuffers = D3D12_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
        }

        // Root signature version
        D3D12_FEATURE_DATA_ROOT_SIGNATURE rootSigFeature = {};
        rootSigFeature.HighestVersion = D3D_ROOT_SIGNATURE_VERSION_1_1;
        const HRESULT rootSignatureResult = m_device->CheckFeatureSupport(
            D3D12_FEATURE_ROOT_SIGNATURE, &rootSigFeature, sizeof(rootSigFeature));
        m_capabilities.dx12.supportsRootSignature1_1 = false;
        if (SUCCEEDED(rootSignatureResult))
        {
            m_capabilities.dx12.supportsRootSignature1_1 = (rootSigFeature.HighestVersion >= D3D_ROOT_SIGNATURE_VERSION_1_1);
        }
        else
        {
            RVX_RHI_WARN("DX12 root signature feature query failed (HRESULT {:#x}); using the root signature 1.0 fallback",
                         static_cast<uint32>(rootSignatureResult));
        }

        // Query the newest shader model first. Older D3D12 runtimes reject an
        // unknown requested model with E_INVALIDARG, so retry their known 6.0
        // ceiling before reporting either capability.
        D3D12_FEATURE_DATA_SHADER_MODEL shaderModel = { D3D_SHADER_MODEL_6_6 };
        HRESULT shaderModelResult = m_device->CheckFeatureSupport(
            D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof(shaderModel));
        if (shaderModelResult == E_INVALIDARG)
        {
            shaderModel = { D3D_SHADER_MODEL_6_0 };
            shaderModelResult = m_device->CheckFeatureSupport(
                D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof(shaderModel));
        }

        m_capabilities.dx12.supportsSM6_0 = false;
        m_capabilities.dx12.supportsSM6_6 = false;
        if (SUCCEEDED(shaderModelResult))
        {
            m_capabilities.dx12.supportsSM6_0 =
                shaderModel.HighestShaderModel >= D3D_SHADER_MODEL_6_0;
            m_capabilities.dx12.supportsSM6_6 =
                shaderModel.HighestShaderModel >= D3D_SHADER_MODEL_6_6;
        }
        else
        {
            RVX_RHI_WARN("DX12 shader model feature query failed (HRESULT {:#x}); reporting SM6.0 and SM6.6 unsupported",
                         static_cast<uint32>(shaderModelResult));
        }

        D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12 = {};
        const HRESULT options12Result = m_device->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12));
        m_capabilities.dx12.supportsEnhancedBarriers =
            SUCCEEDED(options12Result) && options12.EnhancedBarriersSupported;

        // All ordinary textures, placed textures, and swap-chain images enter
        // the engine in COMMON; D3D12 defines that legacy initial state as the
        // COMMON enhanced layout. Buffers do not carry layouts. This lets the
        // command context select one dialect for its complete lifetime without
        // mixing ResourceBarrier and Barrier on the same subresource.
        m_capabilities.dx12.barrierDialect =
            m_capabilities.dx12.supportsEnhancedBarriers
            ? DX12BarrierDialect::Enhanced
            : DX12BarrierDialect::Legacy;

        // Common limits
        m_capabilities.maxTextureSize = 16384;
        m_capabilities.maxTextureLayers = 2048;
        m_capabilities.maxColorAttachments = 8;
        m_capabilities.maxComputeWorkGroupSize[0] = 1024;
        m_capabilities.maxComputeWorkGroupSize[1] = 1024;
        m_capabilities.maxComputeWorkGroupSize[2] = 64;
        m_capabilities.maxPushConstantSize = 256;  // 64 DWORDs

        // D3D12 exposes independent render-target blend state as a core
        // graphics-pipeline contract. Format blendability is queried
        // independently because not every color-renderable format is
        // blendable on every adapter.
        m_capabilities.supportsIndependentColorAttachmentBlend = true;
        for (uint32 value = 1;
             value < static_cast<uint32>(RHIFormat::Count);
             ++value)
        {
            const RHIFormat format = static_cast<RHIFormat>(value);
            const DXGI_FORMAT nativeFormat = ToDXGIFormat(format);
            if (nativeFormat == DXGI_FORMAT_UNKNOWN)
            {
                continue;
            }

            D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
            support.Format = nativeFormat;
            if (FAILED(m_device->CheckFeatureSupport(
                    D3D12_FEATURE_FORMAT_SUPPORT,
                    &support,
                    sizeof(support))))
            {
                continue;
            }

            RHIFormatCapabilities& published =
                m_capabilities.formatCapabilities[value];
            published.colorAttachment =
                (support.Support1 &
                 D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0;
            published.colorAttachmentBlend =
                published.colorAttachment &&
                (support.Support1 & D3D12_FORMAT_SUPPORT1_BLENDABLE) != 0;
        }

        // Bindless support
        m_capabilities.supportsBindless = (options.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2);
        if (m_capabilities.supportsBindless)
        {
            m_capabilities.maxBindlessTextures = 1000000;
            m_capabilities.maxBindlessBuffers = 500000;
        }

        // Feature support
        m_capabilities.supportsComputePipeline = true;
        m_capabilities.supportsAsyncCompute = true;

        // Raytracing
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5 = {};
        if (SUCCEEDED(m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5))))
        {
            m_capabilities.supportsRaytracing = (options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_0);
            m_capabilities.supportsRaytracingPipeline = m_capabilities.supportsRaytracing;
            m_capabilities.supportsRayQuery = (options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1);
            m_capabilities.supportsAccelerationStructureUpdate = m_capabilities.supportsRaytracing;
            // The complete public compacted-size query/resolve/compact-copy
            // path is available whenever the DXR 1.0 command interface is.
            m_capabilities.supportsAccelerationStructureCompaction =
                m_capabilities.supportsRaytracing;
            if (m_capabilities.supportsRaytracing)
            {
                m_capabilities.maxRayRecursionDepth = D3D12_RAYTRACING_MAX_DECLARABLE_TRACE_RECURSION_DEPTH;
                m_capabilities.shaderGroupHandleSize = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
                m_capabilities.shaderGroupHandleAlignment = D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT;
                m_capabilities.shaderTableBaseAlignment = D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;
            }
        }

        // Mesh shaders
        D3D12_FEATURE_DATA_D3D12_OPTIONS7 options7 = {};
        if (SUCCEEDED(m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options7, sizeof(options7))))
        {
            m_capabilities.supportsMeshShaders = (options7.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1);
        }

        // VRS
        D3D12_FEATURE_DATA_D3D12_OPTIONS6 options6 = {};
        if (SUCCEEDED(m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &options6, sizeof(options6))))
        {
            m_capabilities.supportsVariableRateShading = (options6.VariableShadingRateTier >= D3D12_VARIABLE_SHADING_RATE_TIER_1);
        }

        // Dynamic state and advanced features
        m_capabilities.supportsDepthBounds = true;              // DX12 supports depth bounds
        m_capabilities.supportsDynamicLineWidth = false;        // DX12 doesn't support dynamic line width
        m_capabilities.supportsSeparateStencilRef = false;      // DX12 doesn't support separate stencil refs
        m_capabilities.supportsSplitBarrier = true;             // DX12 supports split barriers
        m_capabilities.supportsSecondaryCommandBuffer = true;   // DX12 supports bundles
        m_capabilities.indexedIndirectExecution.supportsFixedCount = true;
        m_capabilities.indexedIndirectExecution.supportsCountBuffer = true;
        m_capabilities.indexedIndirectExecution.supportsFirstInstance = true;
        m_capabilities.indexedIndirectExecution.requiresExactCommandStride = true;
        m_capabilities.indexedIndirectExecution.indexedCommandSize = sizeof(IndirectDrawIndexedCommand);
        m_capabilities.indexedIndirectExecution.minCommandStride = sizeof(IndirectDrawIndexedCommand);
        m_capabilities.indexedIndirectExecution.commandStrideAlignment = 4;
        m_capabilities.indexedIndirectExecution.argumentOffsetAlignment = 4;
        m_capabilities.indexedIndirectExecution.countOffsetAlignment = 4;
        m_capabilities.indexedIndirectExecution.maxDrawCount = UINT32_MAX;
        m_capabilities.indexedIndirectExecution.countValueSize = sizeof(uint32);
        m_capabilities.indexedIndirectExecution.requiredArgumentState = RHIResourceState::IndirectArgument;
        m_capabilities.indexedIndirectExecution.requiredCountState = RHIResourceState::IndirectArgument;
        m_capabilities.supportsIndirectDrawCount =
            m_capabilities.indexedIndirectExecution.supportsCountBuffer;
        m_capabilities.supportsDescriptorSets = true;
        m_capabilities.supportsDynamicDescriptorOffsets = true;
        m_capabilities.maxDescriptorSets = 4;
        m_capabilities.supportsExplicitResourceBarriers = true;
        m_capabilities.supportsBufferRangeBarriers =
            m_capabilities.dx12.barrierDialect == DX12BarrierDialect::Enhanced;
        m_capabilities.supportsExplicitAliasingBarriers = true;
        m_capabilities.emulatesResourceBarriers = false;
        m_capabilities.supportsMemoryBudgetQuery = true;        // DXGI supports memory budget
        m_capabilities.supportsPersistentMapping = true;        // DX12 supports persistent mapping
        m_capabilities.supportsExplicitHeapManagement = true;   // DX12 supports explicit heaps
        // Timestamp frequency is queue-specific in D3D12.  The public RHI
        // projection is deliberately Graphics-only, so do not advertise the
        // feature until the Graphics queue has produced a usable frequency.
        m_capabilities.constantBufferRangeAlignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
        m_capabilities.maxConstantBufferRange = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
        m_capabilities.supportsTimestampQueries = false;
        m_capabilities.timestampFrequency = 0;
        if (m_graphicsQueue)
        {
            uint64 graphicsTimestampFrequency = 0;
            const HRESULT timestampFrequencyResult =
                m_graphicsQueue->GetTimestampFrequency(&graphicsTimestampFrequency);
            if (SUCCEEDED(timestampFrequencyResult) && graphicsTimestampFrequency != 0)
            {
                m_capabilities.supportsTimestampQueries = true;
                m_capabilities.timestampFrequency = graphicsTimestampFrequency;
            }
            else
            {
                const HRESULT deviceRemovedReason = GetDeviceRemovedReason();
                const HRESULT effectiveReason = FAILED(deviceRemovedReason)
                    ? deviceRemovedReason
                    : timestampFrequencyResult;
                if (FAILED(deviceRemovedReason) ||
                    IsDX12TerminalDeviceLossReason(effectiveReason))
                {
                    // Queues, fences, and the owned fault state are fully
                    // initialized before capability discovery.  Preserve the
                    // terminal device fault rather than disguising removal as
                    // an optional timestamp capability gap.
                    HandleDeviceLost(effectiveReason,
                                     RHIDeviceFaultOperation::Context);
                    return false;
                }

                RVX_RHI_WARN(
                    "DX12 Graphics timestamp queries unavailable: GetTimestampFrequency failed (0x{:08X}) or returned zero",
                    static_cast<uint32>(timestampFrequencyResult));
            }
        }
        m_capabilities.supportsOcclusionQueries = true;
        m_capabilities.supportsPipelineStatisticsQueries = true;
        m_capabilities.supportsHostFenceSignal = false;
        m_capabilities.supportsDefaultQueueFenceSignal = true;
        m_capabilities.supportsExplicitQueueFenceSignal = true;
        m_capabilities.supportsQueueFenceWait = true;
        m_capabilities.supportsMultiQueueBatchSubmit = true;
        m_capabilities.supportsQueueSubmissionPlan = true;
        m_capabilities.emulatesQueueFences = false;
        m_capabilities.queueTopology.completionMode = RHIQueueCompletionMode::NativeTimeline;
        m_capabilities.queueTopology.logicalQueueDomains = {
            GPUQueueDomain::Graphics,
            GPUQueueDomain::Compute,
            GPUQueueDomain::Copy,
        };
        m_capabilities.queueTopology.activeDomainCount = 3;

        return true;
    }

    // =============================================================================
    // Frame Management
    // =============================================================================
    void DX12Device::BeginFrame()
    {
        if (QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            return;
        }
        // Wait for the frame we're about to render to complete on GPU
        uint64 fenceValue = m_frameFenceValues[m_frameIndex];
        if (m_frameFence->GetCompletedValue() < fenceValue)
        {
            const HRESULT eventResult =
                m_frameFence->SetEventOnCompletion(fenceValue, m_fenceEvent);
            if (FAILED(eventResult))
            {
                std::lock_guard lock(m_queueSubmissionMutex);
                SettleQueueFailureLocked(eventResult, RHIDeviceFaultOperation::FenceWait);
                return;
            }
            const DWORD waitResult =
                WaitForSingleObjectEx(m_fenceEvent, INFINITE, FALSE);
            if (waitResult == WAIT_FAILED)
            {
                const HRESULT waitError = HRESULT_FROM_WIN32(GetLastError());
                std::lock_guard lock(m_queueSubmissionMutex);
                SettleQueueFailureLocked(waitError, RHIDeviceFaultOperation::FenceWait);
                return;
            }
        }

        // Recycle completed command allocators
        m_allocatorPool.Tick();

        // Reset transient descriptor heaps
        m_descriptorHeapManager.ResetTransientHeaps();
    }

    void DX12Device::EndFrame()
    {
        const auto lock = LockReadyQueue();
        if (!lock || QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            return;
        }
        // Signal fence for this frame
        m_frameFenceValues[m_frameIndex] = m_nextFrameFenceValue++;
        const HRESULT signalResult =
            m_graphicsQueue->Signal(m_frameFence.Get(),
                                    m_frameFenceValues[m_frameIndex]);
        if (FAILED(signalResult))
        {
            SettleQueueFailureLocked(signalResult, RHIDeviceFaultOperation::CommandSubmission);
            return;
        }

        // Advance frame index
        m_frameIndex = (m_frameIndex + 1) % RVX_MAX_FRAME_COUNT;
    }

    void DX12Device::WaitIdle()
    {
        const auto lock = LockReadyQueue();
        if (!lock || QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            return;
        }
        auto waitForQueue = [&](ID3D12CommandQueue* queue)
        {
            if (!queue || QueryRuntimeStatus() !=
                              RHIDeviceRuntimeStatus::Ready)
                return false;

            const uint64 fenceValue = m_nextFrameFenceValue++;
            HRESULT result = queue->Signal(m_frameFence.Get(), fenceValue);
            if (FAILED(result))
            {
                SettleQueueFailureLocked(result, RHIDeviceFaultOperation::Shutdown);
                return false;
            }
            result = m_frameFence->SetEventOnCompletion(fenceValue,
                                                        m_fenceEvent);
            if (FAILED(result))
            {
                SettleQueueFailureLocked(result, RHIDeviceFaultOperation::FenceWait);
                return false;
            }
            if (WaitForSingleObjectEx(m_fenceEvent, INFINITE, FALSE) ==
                WAIT_FAILED)
            {
                SettleQueueFailureLocked(HRESULT_FROM_WIN32(GetLastError()), RHIDeviceFaultOperation::FenceWait);
                return false;
            }
            return true;
        };

        if (!waitForQueue(m_graphicsQueue.Get()) ||
            !waitForQueue(m_computeQueue.Get()) ||
            !waitForQueue(m_copyQueue.Get()))
        {
            return;
        }
        m_allocatorPool.Tick();
    }

    // =============================================================================
    // Resource Creation - Placeholders (implemented in DX12Resources.cpp)
    // =============================================================================
    RHIBufferRef DX12Device::CreateBuffer(const RHIBufferDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::Buffer, desc.size);
        return CreateDX12Buffer(this, desc);
    }

    RHITextureRef DX12Device::CreateTexture(const RHITextureDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::Texture);
        return CreateDX12Texture(this, desc);
    }

    RHITextureViewRef DX12Device::CreateTextureView(RHITexture* texture, const RHITextureViewDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::TextureView);
        return CreateDX12TextureView(this, texture, desc);
    }

    RHISamplerRef DX12Device::CreateSampler(const RHISamplerDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::Sampler);
        return CreateDX12Sampler(this, desc);
    }

    RHIShaderRef DX12Device::CreateShader(const RHIShaderDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::Shader);
        return CreateDX12Shader(this, desc);
    }

    // =============================================================================
    // Memory Heap Management
    // =============================================================================
    RHIHeapRef DX12Device::CreateHeap(const RHIHeapDesc& desc)
    {
        return CreateDX12Heap(this, desc);
    }

    RHITextureRef DX12Device::CreatePlacedTexture(RHIHeap* heap, uint64 offset, const RHITextureDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::Texture);
        return CreateDX12PlacedTexture(this, heap, offset, desc);
    }

    RHIBufferRef DX12Device::CreatePlacedBuffer(RHIHeap* heap, uint64 offset, const RHIBufferDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::Buffer, desc.size);
        return CreateDX12PlacedBuffer(this, heap, offset, desc);
    }

    IRHIDevice::MemoryRequirements DX12Device::GetTextureMemoryRequirements(const RHITextureDesc& desc)
    {
        D3D12_RESOURCE_DESC resourceDesc = {};
        
        switch (desc.dimension)
        {
            case RHITextureDimension::Texture1D:
                resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
                resourceDesc.DepthOrArraySize = static_cast<UINT16>(desc.arraySize);
                break;
            case RHITextureDimension::Texture2D:
                resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                resourceDesc.DepthOrArraySize = static_cast<UINT16>(desc.arraySize);
                break;
            case RHITextureDimension::TextureCube:
                resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                resourceDesc.DepthOrArraySize = static_cast<UINT16>(GetTexturePhysicalLayerCount(desc));
                break;
            case RHITextureDimension::Texture3D:
                resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
                resourceDesc.DepthOrArraySize = static_cast<UINT16>(desc.depth);
                break;
        }
        
        resourceDesc.Width = desc.width;
        resourceDesc.Height = desc.height;
        resourceDesc.MipLevels = static_cast<UINT16>(desc.mipLevels);
        resourceDesc.Format = ToDXGIFormat(desc.format);
        resourceDesc.SampleDesc.Count = static_cast<UINT>(desc.sampleCount);
        resourceDesc.SampleDesc.Quality = 0;
        resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        resourceDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
        
        if (HasFlag(desc.usage, RHITextureUsage::RenderTarget))
            resourceDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (HasFlag(desc.usage, RHITextureUsage::DepthStencil))
            resourceDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        if (HasFlag(desc.usage, RHITextureUsage::UnorderedAccess))
            resourceDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        D3D12_RESOURCE_ALLOCATION_INFO allocInfo = m_device->GetResourceAllocationInfo(0, 1, &resourceDesc);
        
        return {allocInfo.SizeInBytes, allocInfo.Alignment};
    }

    IRHIDevice::MemoryRequirements DX12Device::GetBufferMemoryRequirements(const RHIBufferDesc& desc)
    {
        D3D12_RESOURCE_DESC resourceDesc = {};
        resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        resourceDesc.Width = desc.size;
        resourceDesc.Height = 1;
        resourceDesc.DepthOrArraySize = 1;
        resourceDesc.MipLevels = 1;
        resourceDesc.Format = DXGI_FORMAT_UNKNOWN;
        resourceDesc.SampleDesc.Count = 1;
        resourceDesc.SampleDesc.Quality = 0;
        resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        resourceDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
        
        if (HasFlag(desc.usage, RHIBufferUsage::UnorderedAccess) ||
            HasFlag(desc.usage, RHIBufferUsage::AccelerationStructureStorage))
            resourceDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        D3D12_RESOURCE_ALLOCATION_INFO allocInfo = m_device->GetResourceAllocationInfo(0, 1, &resourceDesc);
        
        return {allocInfo.SizeInBytes, allocInfo.Alignment};
    }

    // =============================================================================
    // Pipeline Creation
    // =============================================================================
    RHIDescriptorSetLayoutRef DX12Device::CreateDescriptorSetLayout(const RHIDescriptorSetLayoutDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::DescriptorSetLayout);
        return CreateDX12DescriptorSetLayout(this, desc);
    }

    RHIPipelineLayoutRef DX12Device::CreatePipelineLayout(const RHIPipelineLayoutDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::PipelineLayout);
        return CreateDX12PipelineLayout(this, desc);
    }

    RHIPipelineRef DX12Device::CreateGraphicsPipeline(const RHIGraphicsPipelineDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::GraphicsPipeline);
        const RHIPipelineValidationResult validation =
            ValidateRHIGraphicsPipelineDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR(
                "DX12 graphics pipeline preflight failed: {}",
                FormatRHIPipelineValidationResult(validation));
            return nullptr;
        }
        const RHIPipelineValidationResult capabilityValidation =
            ValidateRHIGraphicsPipelineCapabilities(desc, m_capabilities);
        if (!capabilityValidation)
        {
            RVX_RHI_ERROR(
                "DX12 graphics pipeline capability preflight failed: {}",
                FormatRHIPipelineValidationResult(capabilityValidation));
            return nullptr;
        }
        return CreateDX12GraphicsPipeline(this, desc);
    }

    RHIPipelineRef DX12Device::CreateComputePipeline(const RHIComputePipelineDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::ComputePipeline);
        return CreateDX12ComputePipeline(this, desc);
    }

    RHIPipelineRef DX12Device::CreateRayTracingPipeline(const RHIRayTracingPipelineDesc& desc)
    {
        if (!m_capabilities.supportsRaytracingPipeline)
        {
            RVX_RHI_WARN("DX12 ray tracing pipeline creation skipped because DXR pipelines are unsupported");
            return nullptr;
        }

        return CreateDX12RayTracingPipeline(this, desc);
    }

    RHIShaderTableRef DX12Device::CreateShaderTable(const RHIShaderTableDesc& desc)
    {
        if (!m_capabilities.supportsRaytracingPipeline)
        {
            RVX_RHI_WARN("DX12 shader table creation skipped because DXR pipelines are unsupported");
            return nullptr;
        }

        return CreateDX12ShaderTable(this, desc);
    }

    RHIAccelerationStructureBuildSizes DX12Device::GetBottomLevelASBuildSizes(const RHIBottomLevelASDesc& desc)
    {
        if (!m_capabilities.supportsRaytracing)
        {
            return {};
        }

        auto validation = ValidateRHIBottomLevelASDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR("DX12 BLAS size query failed: {}", validation.message);
            return {};
        }

        if (!ValidateDX12ASBuildFlags(m_capabilities, desc.buildFlags, "BLAS size query"))
        {
            return {};
        }

        ComPtr<ID3D12Device5> device5;
        if (FAILED(m_device.As(&device5)) || !device5)
        {
            RVX_RHI_ERROR("DX12 BLAS size query requires ID3D12Device5");
            return {};
        }

        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries = BuildDX12GeometryDescs(desc);
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        inputs.Flags = ToD3D12ASBuildFlags(desc.buildFlags);
        inputs.NumDescs = static_cast<UINT>(geometries.size());
        inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        inputs.pGeometryDescs = geometries.data();

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
        device5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
        return ToRHIBuildSizes(info);
    }

    RHIAccelerationStructureBuildSizes DX12Device::GetTopLevelASBuildSizes(const RHITopLevelASDesc& desc)
    {
        if (!m_capabilities.supportsRaytracing)
        {
            return {};
        }

        auto validation = ValidateRHITopLevelASDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR("DX12 TLAS size query failed: {}", validation.message);
            return {};
        }

        if (!ValidateDX12ASBuildFlags(m_capabilities, desc.buildFlags, "TLAS size query"))
        {
            return {};
        }

        ComPtr<ID3D12Device5> device5;
        if (FAILED(m_device.As(&device5)) || !device5)
        {
            RVX_RHI_ERROR("DX12 TLAS size query requires ID3D12Device5");
            return {};
        }

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        inputs.Flags = ToD3D12ASBuildFlags(desc.buildFlags);
        inputs.NumDescs = desc.GetInstanceCount();
        inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
        device5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
        return ToRHIBuildSizes(info);
    }

    RHIAccelerationStructureRef DX12Device::CreateAccelerationStructure(const RHIAccelerationStructureDesc& desc)
    {
        return CreateDX12AccelerationStructure(this, desc);
    }

    RHIAccelerationStructureCompactedSizeQueryRef
    DX12Device::CreateAccelerationStructureCompactedSizeQuery(
        const RHIAccelerationStructureCompactedSizeQueryDesc& desc)
    {
        return CreateDX12AccelerationStructureCompactedSizeQuery(this, desc);
    }

    RHIDescriptorSetRef DX12Device::CreateDescriptorSet(const RHIDescriptorSetDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::DescriptorSet);
        return CreateDX12DescriptorSet(this, desc);
    }

    RHIQueryPoolRef DX12Device::CreateQueryPool(const RHIQueryPoolDesc& desc)
    {
        const RHIQueryValidationResult validation = ValidateRHIQueryPoolDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR("DX12: Query pool creation rejected: {}", validation.message);
            return nullptr;
        }

        if (desc.type == RHIQueryType::Timestamp &&
            (!m_capabilities.supportsTimestampQueries ||
             m_capabilities.timestampFrequency == 0))
        {
            RVX_RHI_ERROR("DX12: Timestamp query creation rejected because Graphics timestamps are unavailable");
            return nullptr;
        }

        return CreateDX12QueryPool(this, desc);
    }

    // =============================================================================
    // Command Context
    // =============================================================================
    RHICommandContextRef DX12Device::CreateCommandContext(RHICommandQueueType type)
    {
        return CreateDX12CommandContext(this, type);
    }

    uint64 DX12Device::SubmitCommandContext(RHICommandContext* context, RHIFence* signalFence)
    {
        const auto lock = LockReadyQueue();
        if (!lock)
        {
            return 0;
        }
        return SubmitDX12CommandContext(this, context, signalFence);
    }

    uint64 DX12Device::SubmitCommandContexts(std::span<RHICommandContext* const> contexts, RHIFence* signalFence)
    {
        const auto lock = LockReadyQueue();
        if (!lock)
        {
            return 0;
        }
        return SubmitDX12CommandContexts(this, contexts, signalFence);
    }

    uint64 DX12Device::SubmitQueuePlan(const RHIQueueSubmissionPlan& plan,
                                       RHIFence* terminalFence)
    {
        const auto lock = LockReadyQueue();
        if (!lock)
        {
            return 0;
        }
        return SubmitDX12QueuePlan(this, plan, terminalFence);
    }

    // =============================================================================
    // SwapChain
    // =============================================================================
    RHISwapChainRef DX12Device::CreateSwapChain(const RHISwapChainDesc& desc)
    {
        return CreateDX12SwapChain(this, desc);
    }

    // =============================================================================
    // Synchronization
    // =============================================================================
    RHIFenceRef DX12Device::CreateFence(uint64 initialValue)
    {
        return CreateDX12Fence(this, initialValue);
    }

    void DX12Device::WaitForFence(RHIFence* fence, uint64 value)
    {
        WaitForDX12Fence(this, fence, value);
    }

    // =============================================================================
    // Upload Resources
    // =============================================================================
    RHIStagingBufferRef DX12Device::CreateStagingBuffer(const RHIStagingBufferDesc& desc)
    {
        return CreateDX12StagingBuffer(this, desc);
    }

    RHIRingBufferRef DX12Device::CreateRingBuffer(const RHIRingBufferDesc& desc)
    {
        return CreateDX12RingBuffer(this, desc);
    }

    // =============================================================================
    // Memory Statistics
    // =============================================================================
    RHIMemoryStats DX12Device::GetMemoryStats() const
    {
        RHIMemoryStats stats = {};

        // Query DXGI adapter memory info
        DXGI_QUERY_VIDEO_MEMORY_INFO localMemoryInfo = {};
        DXGI_QUERY_VIDEO_MEMORY_INFO nonLocalMemoryInfo = {};

        ComPtr<IDXGIAdapter3> adapter3;
        if (m_adapter && SUCCEEDED(m_adapter.As(&adapter3)))
        {
            adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &localMemoryInfo);
            adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocalMemoryInfo);
        }

        stats.budgetBytes = localMemoryInfo.Budget;
        stats.currentUsageBytes = localMemoryInfo.CurrentUsage;
        stats.totalAllocated = localMemoryInfo.CurrentUsage + nonLocalMemoryInfo.CurrentUsage;
        stats.totalUsed = stats.totalAllocated;

        return stats;
    }

    RHIDescriptorDiagnostics DX12Device::GetDescriptorDiagnostics() const
    {
        const auto convert = [](const DX12DescriptorAllocatorStats& source)
        {
            RHIDescriptorAllocatorStats result;
            result.currentPages = source.currentPages;
            result.peakPages = source.peakPages;
            result.activeDescriptors = source.activeDescriptors;
            result.peakActiveDescriptors = source.peakActiveDescriptors;
            result.allocationFailures = source.allocationFailures;
            result.validationFailures = source.validationFailures;
            return result;
        };

        RHIDescriptorDiagnostics diagnostics;
        diagnostics.resourceViews = convert(
            m_descriptorHeapManager.GetCpuCbvSrvUavStats());
        diagnostics.samplers = convert(
            m_descriptorHeapManager.GetCpuSamplerStats());
        diagnostics.renderTargets = convert(
            m_descriptorHeapManager.GetRTVStats());
        diagnostics.depthStencils = convert(
            m_descriptorHeapManager.GetDSVStats());
        return diagnostics;
    }

    // =============================================================================
    // Debug Resource Groups
    // =============================================================================
    void DX12Device::BeginResourceGroup(const char* name)
    {
        // PIX markers for resource grouping
        // Note: This is primarily useful during resource creation capture
        (void)name;
    }

    void DX12Device::EndResourceGroup()
    {
        // End PIX resource group
    }

} // namespace RVX
