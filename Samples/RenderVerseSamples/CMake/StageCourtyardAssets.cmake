cmake_minimum_required(VERSION 3.25)

# Optional real-asset showcase package. Never download sources, promote usage
# eligibility, delete a previous package or stage authoring models at runtime.
foreach(key REPOSITORY_ROOT BINARY_ROOT DESTINATION_ROOT COOK_EXECUTABLE CATALOG_WRITER)
    if(NOT DEFINED ${key} OR "${${key}}" STREQUAL "")
        message(FATAL_ERROR "${key} is required")
    endif()
endforeach()
file(REAL_PATH "${BINARY_ROOT}" build_root)
cmake_path(ABSOLUTE_PATH DESTINATION_ROOT NORMALIZE OUTPUT_VARIABLE requested_destination)
cmake_path(GET requested_destination PARENT_PATH output_parent)
cmake_path(GET requested_destination FILENAME output_name)
if(NOT IS_DIRECTORY "${output_parent}")
    message(FATAL_ERROR "Create the output parent inside the build tree before staging")
endif()
file(REAL_PATH "${output_parent}" output_parent)
set(destination "${output_parent}/${output_name}")
cmake_path(IS_PREFIX build_root "${destination}" NORMALIZE contained)
if(NOT contained OR destination STREQUAL build_root OR NOT EXISTS "${build_root}/CMakeCache.txt")
    message(FATAL_ERROR "Courtyard output must be a child of a configured build tree")
endif()
if(EXISTS "${destination}")
    message(FATAL_ERROR "Use a new destination; an existing courtyard package is never overwritten")
endif()
file(MAKE_DIRECTORY "${destination}/cooked")
file(WRITE "${destination}/catalog.json"
    "{\"schemaId\":\"RVX.SampleAssetCatalog\",\"schemaVersion\":4,\"assets\":[]}\n")

function(cook_asset id source_catalog source_id relative kind policy)
    cmake_path(GET source_catalog PARENT_PATH catalog_root)
    set(source "${catalog_root}/${relative}")
    cmake_path(GET source PARENT_PATH source_root)
    cmake_path(GET source FILENAME source_file)
    cmake_path(GET source STEM stem)
    set(cooked "${destination}/cooked/${id}")
    if(NOT EXISTS "${source}")
        message(FATAL_ERROR "Required local showcase asset is missing: ${source}")
    endif()
    set(model_options)
    if(kind STREQUAL "model")
        list(APPEND model_options --model-only)
    endif()
    execute_process(COMMAND "${COOK_EXECUTABLE}"
        --source "${source_root}" --output "${cooked}"
        --manifest "${cooked}/CookManifest.rvxmanifest"
        --non-recursive --fail-on-errors ${model_options}
        RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "Cook failed for ${source_id}; partial package remains diagnostic-only")
    endif()
    execute_process(COMMAND "${CATALOG_WRITER}"
        --input-catalog "${destination}/catalog.json"
        --output-catalog "${destination}/catalog.json"
        --source-catalog "${source_catalog}"
        --asset-root "${destination}" --source-root "${source_root}"
        --manifest "${cooked}/CookManifest.rvxmanifest" --cooked-root "${cooked}"
        --cooked-root-relative "cooked/${id}" --asset-id "${id}" --asset-kind "${kind}"
        --asset-path-relative "cooked/${id}/${stem}.rva" --source-path "${source_file}"
        --source-name "${source_id}" --source-uri "repo://licensed-source-catalog"
        --source-version "1" --attribution "Preserved from source catalog"
        --modification-notice "Cooked for the RenderVerseX courtyard showcase; source attribution preserved."
        --derived-from "${source_id}" --generation-recipe "courtyard-cook-v1"
        --usage-policy "${policy}" --qualification-eligible false
        RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "Licensed catalog admission failed for ${source_id}")
    endif()
endfunction()

set(builtin "${REPOSITORY_ROOT}/Samples/RenderVerseSamples/Assets/catalog.json")
cook_asset(courtyard-sponza-v1 "${builtin}" crytek-sponza
    models/crytek-sponza/scene.gltf model development-only)
cook_asset(courtyard-porsche-v1 "${REPOSITORY_ROOT}/assets/catalog.json"
    free-1975-porsche-911-930-turbo models/free_1975_porsche_911_930_turbo/scene.gltf
    model optional-nightly)
cook_asset(courtyard-environment-v1 "${builtin}" kloofendal-48d-partly-cloudy-pure-sky
    environments/kloofendal-48d-partly-cloudy-pure-sky/kloofendal_48d_partly_cloudy_puresky_2k.hdr
    environment development-only)
file(COPY_FILE "${REPOSITORY_ROOT}/Samples/RenderVerseSamples/Manifests/renderverse-samples.json"
    "${destination}/renderverse-samples.json")
file(SHA256 "${destination}/catalog.json" catalog_hash)
file(WRITE "${destination}/.rvx-courtyard-ready" "${catalog_hash}\n")
message(STATUS "Cooked-only courtyard package admitted: ${destination}")
