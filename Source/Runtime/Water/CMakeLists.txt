add_library(RVX_Water STATIC
    Include/Water/River.h
    Include/Water/WaterModule.h
    Include/Water/WaterSurface.h
    Private/River.cpp
    Private/RiverRenderFeature.cpp
    Private/RiverRenderFeature.h
    Private/SurfaceRenderer.cpp
    Private/SurfaceRenderer.h
    Private/WaterModule.cpp
    Private/WaterRenderFeature.cpp
    Private/WaterRenderFeature.h
    Private/WaterSurface.cpp
)
add_library(RVX::Water ALIAS RVX_Water)

target_include_directories(RVX_Water
    PUBLIC Include
    PRIVATE Private
)

target_link_libraries(RVX_Water
    PUBLIC
        RVX::Core
        RVX::ModuleApi
        RVX::Scene
    PRIVATE
        RVX::Render
)

rvx_register_module_target(
    TARGET RVX_Water
    MODULE Water
    ALIASES RVX::Water
)
