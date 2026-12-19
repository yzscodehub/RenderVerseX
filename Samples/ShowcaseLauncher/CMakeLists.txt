find_package(nlohmann_json CONFIG REQUIRED)

add_executable(RVXShowcaseLauncher WIN32 Launcher.cpp)
target_compile_features(RVXShowcaseLauncher PRIVATE cxx_std_20)
target_compile_definitions(RVXShowcaseLauncher PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(RVXShowcaseLauncher PRIVATE
    nlohmann_json::nlohmann_json comctl32 gdi32 ole32 shell32 user32 windowscodecs
)
set_target_properties(RVXShowcaseLauncher PROPERTIES
    FOLDER "Samples/Product"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>"
    VS_DEBUGGER_WORKING_DIRECTORY "$<TARGET_FILE_DIR:RVXShowcaseLauncher>"
)
if(MSVC)
    target_compile_options(RVXShowcaseLauncher PRIVATE /utf-8)
endif()

find_package(Python3 3.8 COMPONENTS Interpreter REQUIRED)
set(_rvx_showcase_catalog "${CMAKE_CURRENT_SOURCE_DIR}/../RenderVerseSamples/Showcases/ShowcaseCatalog.json")
set(_rvx_sample_manifest "${CMAKE_CURRENT_SOURCE_DIR}/../RenderVerseSamples/Manifests/renderverse-samples.json")
set(_rvx_catalog_tool "${CMAKE_SOURCE_DIR}/Scripts/stage_showcase_catalog.py")
set(_rvx_desktop_catalog "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/ShowcaseCatalog.json")
add_custom_command(
    OUTPUT "${_rvx_desktop_catalog}"
    COMMAND "${Python3_EXECUTABLE}" -B "${_rvx_catalog_tool}"
        --catalog "${_rvx_showcase_catalog}" --manifest "${_rvx_sample_manifest}"
        --output "${_rvx_desktop_catalog}"
    DEPENDS "${_rvx_catalog_tool}" "${_rvx_showcase_catalog}" "${_rvx_sample_manifest}"
    COMMENT "Validating showcase cameras, lab aliases and benchmark packages"
    VERBATIM
)
# The configuration-specific JSON is staged runtime data. Keep the
# dependency explicit so edits to the catalog also stage without a relink.
add_custom_target(RVXShowcaseCatalog DEPENDS "${_rvx_desktop_catalog}")
set_target_properties(RVXShowcaseCatalog PROPERTIES FOLDER "Samples/Assets")
rvx_register_module_target(TARGET RVXShowcaseCatalog MODULE Samples)
add_dependencies(RVXShowcaseLauncher RVXShowcaseCatalog)
rvx_register_module_target(TARGET RVXShowcaseLauncher MODULE Samples)
