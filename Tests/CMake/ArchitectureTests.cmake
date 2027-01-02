# Checks of the structure, not of the behaviour.
rvx_add_gtest(
    NAME GPUSceneShaderSchemaArchitectureValidation
    LANE architecture
    SOURCES GPUSceneShaderSchemaArchitectureValidation/main.cpp
    DEFINES RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    TAGS subsystem.render suite.shader-schema
    TIMEOUT 30
)

add_executable(RHIBackendFactoryLinkClosureValidation
    RHIBackendFactoryLinkClosureValidation/main.cpp
)
target_link_libraries(RHIBackendFactoryLinkClosureValidation PRIVATE
    RVX::RHI_BackendFactory
)
target_compile_features(RHIBackendFactoryLinkClosureValidation PRIVATE cxx_std_20)
rvx_add_validation_test(
    LANE architecture
    NAME Architecture.RHIBackendFactoryLinkClosure
    COMMAND RHIBackendFactoryLinkClosureValidation
    BUILD_TARGETS RHIBackendFactoryLinkClosureValidation
    TIMEOUT 30
)

add_executable(RendererCompositionLinkClosureValidation
    RendererCompositionLinkClosureValidation/main.cpp
)
target_link_libraries(RendererCompositionLinkClosureValidation PRIVATE
    RVX::Render
)
target_compile_features(RendererCompositionLinkClosureValidation PRIVATE cxx_std_20)
rvx_add_validation_test(
    LANE architecture
    NAME Architecture.RendererCompositionLinkClosure
    COMMAND RendererCompositionLinkClosureValidation
    BUILD_TARGETS RendererCompositionLinkClosureValidation
    TAGS subsystem.render suite.link-closure
    TIMEOUT 30
)

find_package(Python3 COMPONENTS Interpreter REQUIRED)

# CMake writes the inventory from the registered targets.
rvx_add_validation_test(
    LANE architecture
    NAME Architecture.Modules
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_SOURCE_DIR}/Tools/modules.py
        --inventory ${RVX_MODULE_INVENTORY}
    TIMEOUT 30
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    REQUIRED_FILES
        "${CMAKE_SOURCE_DIR}/cmake/modules.json"
        "${RVX_MODULE_INVENTORY}"
)

rvx_add_validation_test(
    LANE architecture
    NAME Architecture.GoogleTestMetadata
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/Scripts/test_gtest_metadata.py
        --cmake "${CMAKE_COMMAND}" --ctest "${CMAKE_CTEST_COMMAND}"
        --generator "${CMAKE_GENERATOR}"
    TIMEOUT 60
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

rvx_add_validation_test(
    LANE architecture
    NAME Architecture.ModuleInventoryCMake
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/Scripts/test_module_inventory_cmake.py
        -v
    TIMEOUT 60
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    REQUIRED_FILES
        "${CMAKE_SOURCE_DIR}/cmake/RVXModuleInventory.cmake"
)
