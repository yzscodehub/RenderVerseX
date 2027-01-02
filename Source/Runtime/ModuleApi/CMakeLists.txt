# =============================================================================
# ModuleApi - how an optional module joins the engine
# =============================================================================
# Modules implement this interface, Engine calls it. Neither knows the other.
# =============================================================================
add_library(RVX_ModuleApi STATIC)

target_sources(RVX_ModuleApi PRIVATE
    Private/ProcessorRegistrar.cpp
)

target_include_directories(RVX_ModuleApi PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/Include>
    $<INSTALL_INTERFACE:include>
)

target_link_libraries(RVX_ModuleApi PUBLIC
    RVX_Core
    RVX::ECS
    RVX::Scene
)

add_library(RVX::ModuleApi ALIAS RVX_ModuleApi)

rvx_register_module_target(
    TARGET RVX_ModuleApi
    MODULE ModuleApi
    ALIASES RVX::ModuleApi
)
