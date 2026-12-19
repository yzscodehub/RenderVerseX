cmake_minimum_required(VERSION 3.25)
foreach(key REPOSITORY_ROOT BINARY_ROOT DESTINATION_ROOT COOK_EXECUTABLE CATALOG_WRITER)
    if(NOT DEFINED ${key} OR "${${key}}" STREQUAL "")
        message(FATAL_ERROR "${key} is required")
    endif()
endforeach()
file(REAL_PATH "${BINARY_ROOT}" build_root)
cmake_path(ABSOLUTE_PATH DESTINATION_ROOT NORMALIZE OUTPUT_VARIABLE destination)
cmake_path(GET destination PARENT_PATH parent)
if(NOT IS_DIRECTORY "${parent}" OR NOT EXISTS "${build_root}/CMakeCache.txt")
    message(FATAL_ERROR "Expected existing output parent inside configured build tree")
endif()
file(REAL_PATH "${parent}" parent)
cmake_path(GET destination FILENAME name)
set(destination "${parent}/${name}")
cmake_path(IS_PREFIX build_root "${destination}" NORMALIZE contained)
if(NOT contained OR destination STREQUAL build_root OR EXISTS "${destination}")
    message(FATAL_ERROR "Authored scene requires a new build-local package destination")
endif()
set(source "${REPOSITORY_ROOT}/assets/models/grey-white-room")
set(environment_profile "${REPOSITORY_ROOT}/Samples/RenderVerseSamples/AssetRecipes/AuthoredLivingRoomEnvironment.rvxprofile")
set(recipe grey-white-room-cook-v2-high-environment)
if(DEFINED IRRADIANCE_SOURCE_ROOT)
    file(REAL_PATH "${IRRADIANCE_SOURCE_ROOT}" probe_root)
    cmake_path(IS_PREFIX build_root "${probe_root}" NORMALIZE valid_probe_root)
    if(NOT valid_probe_root OR NOT EXISTS "${probe_root}/environment/Sky19-world.rvxprobes"
       OR NOT EXISTS "${probe_root}/catalog.json")
        message(FATAL_ERROR "Expected a verified local lighting bake inside this build directory")
    endif()
    set(source "${probe_root}")
    set(environment_profile "${REPOSITORY_ROOT}/Samples/RenderVerseSamples/AssetRecipes/AuthoredLivingRoomLocal.rvxprofile")
    set(recipe grey-white-room-cook-v3-local-irradiance)
endif()
file(MAKE_DIRECTORY "${destination}/cooked")
file(WRITE "${destination}/catalog.json" "{\"schemaId\":\"RVX.SampleAssetCatalog\",\"schemaVersion\":4,\"assets\":[]}\n")
foreach(kind model environment)
    if(kind STREQUAL "model")
        set(id grey-white-room-v1)
        set(source_id grey-white-room-source)
        set(source_root "${source}")
        set(input living_room_extended.gltf)
        set(stem living_room_extended)
        set(extra --model-only)
    else()
        set(id grey-white-room-environment-v1)
        set(source_id grey-white-room-environment-source)
        set(source_root "${source}/environment")
        set(input Sky19-world.hdr)
        set(stem Sky19-world)
        set(extra --profile "${environment_profile}")
    endif()
    set(output "${destination}/cooked/${id}")
    execute_process(COMMAND "${COOK_EXECUTABLE}" --source "${source_root}" --output "${output}"
        --manifest "${output}/CookManifest.rvxmanifest" --non-recursive --fail-on-errors ${extra}
        RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "Authored scene ${kind} cook failed")
    endif()
    execute_process(COMMAND "${CATALOG_WRITER}" --input-catalog "${destination}/catalog.json"
        --output-catalog "${destination}/catalog.json" --source-catalog "${source}/catalog.json"
        --asset-root "${destination}" --source-root "${source_root}"
        --manifest "${output}/CookManifest.rvxmanifest" --cooked-root "${output}"
        --cooked-root-relative "cooked/${id}" --asset-id "${id}" --asset-kind "${kind}"
        --asset-path-relative "cooked/${id}/${stem}.rva" --source-path "${input}"
        --source-name "The Grey and White Room" --source-uri https://benedikt-bitterli.me/resources/
        --source-version 2b9fc945d7016048fe7099d67de9024241714ff3
        --attribution "Wig42 CC-BY-3.0; original source metadata retained"
        --modification-notice "Cooked glTF adaptation and reprojected authored environment; original geometry and camera preserved."
        --derived-from "${source_id}" --generation-recipe "${recipe}"
        --usage-policy optional-nightly --qualification-eligible false RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "Authored scene ${kind} catalog admission failed")
    endif()
endforeach()
file(COPY_FILE "${REPOSITORY_ROOT}/Samples/RenderVerseSamples/Manifests/renderverse-samples.json"
    "${destination}/renderverse-samples.json")
file(SHA256 "${destination}/catalog.json" hash)
file(WRITE "${destination}/.rvx-authored-scene-ready" "${hash}\n")
