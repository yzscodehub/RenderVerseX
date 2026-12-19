add_library(RVX_Nature STATIC Private/NatureScene.cpp)
target_include_directories(RVX_Nature PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/Include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(RVX_Nature PUBLIC RVX::Core RVX::ECS RVX::Scene RVX::RenderContracts)
add_library(RVX::Nature ALIAS RVX_Nature)
rvx_register_module_target(TARGET RVX_Nature MODULE Nature ALIASES RVX::Nature)
