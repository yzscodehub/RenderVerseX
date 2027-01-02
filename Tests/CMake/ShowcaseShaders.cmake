# Cooked shaders for the showcase scenes. rvx.py capture and the showcase tools read them from
# Tests/Fixtures/Gfx25CandidateShaders. Building the targets does not register any test.
file(GLOB_RECURSE _rvx_showcase_shader_sources
    CONFIGURE_DEPENDS
    LIST_DIRECTORIES FALSE
    "${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Shaders/*.hlsl"
    "${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Shaders/*.hlsli")

function(rvx_add_showcase_shaders _rvx_backend_name)
    string(TOLOWER "${_rvx_backend_name}" _rvx_backend_lower)
    set(_rvx_shader_root
        "${CMAKE_CURRENT_BINARY_DIR}/Fixtures/Gfx25CandidateShaders/${_rvx_backend_name}")
    set(_rvx_shader_stamp
        "${_rvx_shader_root}/.rvx-gfx25-candidate-${_rvx_backend_lower}-shaders")
    set(_rvx_shader_target
        "RVXGfx25CandidateCookedShaders${_rvx_backend_name}")
    if(NOT TARGET ${_rvx_shader_target})
        # Always check content when this opt-in target is requested. A
        # timestamp-only stamp cannot detect preserved mtimes or missing files.
        add_custom_target(${_rvx_shader_target}
            COMMAND "${CMAKE_COMMAND}"
                "-DRVX_FIXTURE_MODE=Ensure"
                "-DRVX_SOURCE_DIR=${CMAKE_SOURCE_DIR}"
                "-DRVX_BUILD_DIR=${CMAKE_BINARY_DIR}"
                "-DRVX_COOKER=$<TARGET_FILE:RVXCook>"
                "-DRVX_BACKEND=${_rvx_backend_name}"
                -P "${CMAKE_SOURCE_DIR}/Tests/CMake/ShowcaseShaderFixture.cmake"
            DEPENDS
                RVXCook
                "${CMAKE_SOURCE_DIR}/Tests/CMake/ShowcaseShaderFixture.cmake"
                "${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Shaders/Programs.rvxshadercatalog.json"
                ${_rvx_showcase_shader_sources}
            BYPRODUCTS
                "${_rvx_shader_stamp}"
                "${_rvx_shader_root}.sha256"
            VERBATIM)
        rvx_register_module_target(
            TARGET ${_rvx_shader_target}
            MODULE Tests)
    endif()
endfunction()

if(WIN32 AND TARGET RenderVerseSamplesCooked AND TARGET RVXCook)
    if(RVX_ENABLE_DX12)
        rvx_add_showcase_shaders(DX12)
    endif()
    if(RVX_ENABLE_VULKAN)
        rvx_add_showcase_shaders(Vulkan)
    endif()
endif()
