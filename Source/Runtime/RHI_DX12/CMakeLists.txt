# =============================================================================
# RHI_DX12 Module - DirectX 12 backend implementation
# =============================================================================
add_library(RVX_RHI_DX12 STATIC)

target_sources(RVX_RHI_DX12 PRIVATE
    Private/DX12Device.cpp
    Private/DX12CommandContext.cpp
    Private/DX12IndirectExecution.cpp
    Private/DX12CommandAllocatorPool.cpp
    Private/DX12Resources.cpp
    Private/DX12Pipeline.cpp
    Private/DX12PipelineCache.cpp
    Private/DX12Query.cpp
    Private/DX12DescriptorHeap.cpp
    Private/DX12SwapChain.cpp
    Private/DX12Upload.cpp
)

target_include_directories(RVX_RHI_DX12 PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/Include>
    $<INSTALL_INTERFACE:include>
)

target_include_directories(RVX_RHI_DX12 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Private
)

target_link_libraries(RVX_RHI_DX12 PUBLIC
    RVX::RHI
)

# Windows SDK libraries
target_link_libraries(RVX_RHI_DX12 PRIVATE
    d3d12
    dxgi
    dxguid
)

if(RVX_DX12_USE_D3D12MA)
    set(rvx_d3d12ma_target "")
    if(TARGET GPUOpen::D3D12MemoryAllocator)
        set(rvx_d3d12ma_target GPUOpen::D3D12MemoryAllocator)
    elseif(TARGET unofficial::D3D12MemoryAllocator)
        set(rvx_d3d12ma_target unofficial::D3D12MemoryAllocator)
    elseif(TARGET D3D12MemoryAllocator)
        set(rvx_d3d12ma_target D3D12MemoryAllocator)
    endif()
    if(rvx_d3d12ma_target)
        target_link_libraries(RVX_RHI_DX12 PRIVATE ${rvx_d3d12ma_target})
        set_property(TARGET RVX_RHI_DX12 PROPERTY RVX_DX12_ALLOCATOR_TARGET "${rvx_d3d12ma_target}")
        target_compile_definitions(RVX_RHI_DX12 PRIVATE RVX_USE_D3D12MA=1)
        message(STATUS "DX12 resource allocator: ${rvx_d3d12ma_target}")
    else()
        message(STATUS "DX12 resource allocator: committed (D3D12MA package unavailable)")
    endif()
else()
    message(STATUS "DX12 resource allocator: committed (RVX_DX12_USE_D3D12MA=OFF)")
endif()

add_library(RVX::RHI_DX12 ALIAS RVX_RHI_DX12)

rvx_register_module_target(
    TARGET RVX_RHI_DX12
    MODULE RHI_DX12
    ALIASES RVX::RHI_DX12
)
