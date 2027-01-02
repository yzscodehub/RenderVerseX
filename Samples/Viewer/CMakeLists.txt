find_package(nlohmann_json CONFIG REQUIRED)

add_executable(RenderVerseViewer
    main.cpp
    SceneFile.cpp
    SceneFile.h
)
target_compile_features(RenderVerseViewer PRIVATE cxx_std_20)
target_link_libraries(RenderVerseViewer PRIVATE
    RVX::AssetImport
    RVX::Core
    RVX::Engine
    RVX::EngineDevelopmentComposition
    RVX::Geometry
    RVX::HAL
    RVX::Particle
    RVX::Render
    RVX::ResourceRuntime
    RVX::ResourceSceneAdapters
    RVX::RHI
    RVX::RuntimeServices
    RVX::Scene
    RVX::Water
    RVX::World
    nlohmann_json::nlohmann_json
)
set_target_properties(RenderVerseViewer PROPERTIES
    FOLDER "Samples"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>"
    VS_DEBUGGER_WORKING_DIRECTORY "$<TARGET_FILE_DIR:RenderVerseViewer>"
)
rvx_register_module_target(
    TARGET RenderVerseViewer
    MODULE Samples
)
