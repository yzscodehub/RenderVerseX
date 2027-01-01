# Deterministic behavioural validation of isolated runtime modules.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
rvx_add_validation_test(
    LANE unit
    NAME ShowcaseCatalogSourceValidation
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/test_showcase_catalog.py -v
    REQUIRED_FILES
        ${CMAKE_SOURCE_DIR}/Scripts/stage_showcase_catalog.py
        ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Showcases/ShowcaseCatalog.json
        ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Manifests/renderverse-samples.json
    TAGS product.samples subsystem.render trait.contract
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
rvx_add_validation_test(
    LANE unit
    NAME BistroManifestRefreshValidation
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/test_bistro_manifest_refresh.py -v
    REQUIRED_FILES ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Tools/stage_bistro.py
    TAGS product.samples subsystem.render trait.contract
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
if(TARGET RVXShowcaseLauncher)
    rvx_add_validation_test(
        LANE unit
        NAME ShowcaseLauncherCatalogSelfTest
        COMMAND $<TARGET_FILE:RVXShowcaseLauncher> --self-test
        BUILD_TARGETS RVXShowcaseLauncher
        TAGS product.samples subsystem.render trait.contract
        TIMEOUT 30
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:RVXShowcaseLauncher>"
    )
    rvx_add_validation_test(
        LANE unit
        NAME ShowcaseScenePassOwnersValidation
        COMMAND pwsh -NoProfile -ExecutionPolicy Bypass -File
            ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/test_scene_pass_owners.ps1
        REQUIRED_FILES
            ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1
            ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1
            ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Tools/SceneGIEvidence.ps1
        TAGS product.samples subsystem.render trait.contract
        TIMEOUT 30
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    rvx_add_validation_test(
        LANE unit
        NAME ShowcaseDrawSubmissionContract
        COMMAND pwsh -NoProfile -ExecutionPolicy Bypass -File
            ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/test_draw_submission_contract.ps1
        REQUIRED_FILES
            ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Tools/CompareDrawSubmission.ps1
            ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1
            ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Tools/ShowcaseSubmissionEvidence.ps1
        TAGS product.samples subsystem.render trait.contract
        TIMEOUT 30
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
endif()
rvx_add_validation_test(
    LANE unit
    NAME ShowcaseFrameTailsValidation
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/test_frame_tails.py
    REQUIRED_FILES
        ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Tools/analyze_frame_tails.py
    TAGS product.samples subsystem.render trait.contract
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
rvx_add_validation_test(
    LANE unit
    NAME ShowcaseDeliveryMatrixValidation
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/Delivery/test_matrix.py
    REQUIRED_FILES
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/Delivery/matrix.py
        ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Tools/analyze_frame_tails.py
    TAGS product.samples subsystem.render trait.contract
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
rvx_add_validation_test(
    LANE unit
    NAME ShowcaseHistoryParityValidation
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/Delivery/test_history_parity.py
    REQUIRED_FILES
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/Delivery/history_parity.py
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/Delivery/matrix.py
    TAGS product.samples subsystem.render trait.contract
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
rvx_add_validation_test(
    LANE unit
    NAME ShowcaseGpuSummaryValidation
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/test_showcase_gpu.py
    REQUIRED_FILES ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Tools/summarize_showcase_gpu.py
    TAGS product.samples subsystem.render trait.contract
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
rvx_add_validation_test(
    LANE unit
    NAME ShowcaseWorkerObservationValidation
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/test_compare_render_workers.py
    REQUIRED_FILES ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Tools/compare_render_workers.py
    TAGS product.samples subsystem.render trait.contract
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
rvx_add_validation_test(
    LANE unit
    NAME ShowcaseGpuVariantValidation
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/test_compare_gpu_variants.py
    REQUIRED_FILES
        ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Tools/compare_gpu_variants.py
        ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Tools/diagnose_showcase.py
    TAGS product.samples subsystem.render trait.contract
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
rvx_add_validation_test(
    LANE unit
    NAME ShowcaseDiagnosticPairValidation
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/test_diagnose_showcase.py
    TAGS product.samples subsystem.render trait.contract
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
rvx_add_validation_test(
    LANE unit
    NAME ShowcaseReflectionReferenceValidation
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/test_ssr_resolve.py
    TAGS product.samples subsystem.render trait.contract
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
rvx_add_validation_test(
    LANE unit
    NAME ShowcaseGiReferenceValidation
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/test_gi_transport.py
    TAGS product.samples subsystem.render trait.contract
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
rvx_add_validation_test(
    LANE unit
    NAME ShowcasePreviewSourceValidation
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/test_showcase_previews.py -v
    REQUIRED_FILES ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Tools/stage_showcase_previews.py
    TAGS product.samples subsystem.render trait.contract
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
rvx_add_validation_test(
    LANE unit
    NAME WorkshopSourceContractValidation
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/test_workshop_source_contract.py
    REQUIRED_FILES ${CMAKE_SOURCE_DIR}/Scripts/Assets/generate_workshop_catalog.py
    TAGS product.samples subsystem.resource trait.contract
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
rvx_add_validation_test(
    LANE unit
    NAME TransparencyShowcaseReviewSelfTest
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/test_transparency_showcase.py -v
    REQUIRED_FILES ${CMAKE_SOURCE_DIR}/Scripts/check_render_quality_transparency.py
    TAGS subsystem.render trait.contract suite.transparency
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set(RVX_VISUAL_GOLDEN_REPORT_SELFTEST_IMAGE
    "${CMAKE_CURRENT_SOURCE_DIR}/Golden/ModelViewer/R7_DX11_320x180.ppm")
if(EXISTS "${RVX_VISUAL_GOLDEN_REPORT_SELFTEST_IMAGE}")
    rvx_add_validation_test(
        LANE unit
        NAME VisualGoldenValidationReportSelfTest
        COMMAND $<TARGET_FILE:VisualGoldenValidation>
            --expected "${RVX_VISUAL_GOLDEN_REPORT_SELFTEST_IMAGE}"
            --actual "${RVX_VISUAL_GOLDEN_REPORT_SELFTEST_IMAGE}"
            --report "${CMAKE_CURRENT_BINARY_DIR}/VisualGoldenValidationReportSelfTest.json"
            --tolerance 0.0
            --max-different-pixels 0
        BUILD_TARGETS VisualGoldenValidation
        TAGS subsystem.validation suite.visual-golden
        TIMEOUT 30
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
endif()
if(TARGET SampleReportContentValidation)
    rvx_add_validation_test(
        LANE unit
        NAME SampleReportContentValidationSelfTest
        COMMAND $<TARGET_FILE:SampleReportContentValidation> --self-test
        BUILD_TARGETS SampleReportContentValidation
        TAGS subsystem.validation suite.sample-report
        TIMEOUT 30
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
endif()
rvx_add_gtest(
    NAME EcsEntityValidation
    LANE unit
    SOURCES EcsEntityValidation/main.cpp
    LIBS RVX::ECS
    TAGS subsystem.ecs
    TIMEOUT 30
)

if(TARGET SampleAssetCatalogValidation)
    target_compile_definitions(SampleAssetCatalogValidation PRIVATE
        RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
endif()

rvx_add_gtest(
    NAME EcsFragmentQueryValidation
    LANE unit
    SOURCES EcsFragmentQueryValidation/main.cpp
    LIBS RVX::ECS
    TAGS subsystem.ecs
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsCommandTransactionValidation
    LANE unit
    SOURCES EcsCommandTransactionValidation/main.cpp
    LIBS RVX::ECS
    TAGS subsystem.ecs
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsSchedulerValidation
    LANE unit
    SOURCES EcsSchedulerValidation/main.cpp
    LIBS RVX::ECS
    TAGS subsystem.ecs
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsTransformHierarchyValidation
    LANE unit
    SOURCES EcsTransformHierarchyValidation/main.cpp
    LIBS RVX::Scene
    TAGS subsystem.scene subsystem.ecs
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsCleanupValidation
    LANE unit
    SOURCES EcsCleanupValidation/main.cpp
    LIBS RVX::Scene
    TAGS subsystem.scene subsystem.ecs
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsChangeTrackingValidation
    LANE unit
    SOURCES EcsChangeTrackingValidation/main.cpp
    LIBS RVX::Scene
    TAGS subsystem.scene subsystem.ecs
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsSpatialIndexValidation
    LANE unit
    SOURCES EcsSpatialIndexValidation/main.cpp
    LIBS RVX::Scene
    TAGS subsystem.scene subsystem.ecs suite.spatial
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsPhysicsValidation
    LANE unit
    SOURCES EcsPhysicsValidation/main.cpp
    LIBS RVX::PhysicsSceneAdapters
    TAGS subsystem.scene subsystem.ecs subsystem.physics
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsAnimationValidation
    LANE unit
    SOURCES EcsAnimationValidation/main.cpp
    LIBS RVX::AnimationSceneAdapters
    TAGS subsystem.scene subsystem.ecs subsystem.animation
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsResourceAnimationEvaluatorValidation
    LANE unit
    SOURCES EcsResourceAnimationEvaluatorValidation/main.cpp
    LIBS RVX::AnimationSceneAdapters
    TAGS subsystem.resource subsystem.scene subsystem.ecs subsystem.animation
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsAnimationAssetServiceValidation
    LANE unit
    SOURCES EcsAnimationAssetServiceValidation/main.cpp
    LIBS
        RVX::AnimationSceneAdapters
        RVX::Audio
        RVX::Engine
        RVX::PhysicsSceneAdapters
        RVX::ResourceSceneAdapters
        RVX::Scripting
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Engine/Private/ECS
    TAGS subsystem.resource subsystem.scene subsystem.ecs subsystem.animation
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsAudioValidation
    LANE unit
    SOURCES EcsAudioValidation/main.cpp
    LIBS RVX::Audio
    TAGS subsystem.scene subsystem.ecs subsystem.audio
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsScriptingValidation
    LANE unit
    SOURCES EcsScriptingValidation/main.cpp
    LIBS RVX::Scripting
    TAGS subsystem.scripting subsystem.scene subsystem.ecs
    TIMEOUT 30
)

rvx_add_gtest(
    NAME NatureValidation
    LANE unit
    SOURCES NatureValidation/main.cpp
    LIBS RVX::Nature
    TAGS subsystem.scene subsystem.ecs
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsSceneSnapshotValidation
    LANE unit
    SOURCES EcsSceneSnapshotValidation/main.cpp
    LIBS RVX::Scene
    TAGS subsystem.scene subsystem.ecs
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsSkinningSnapshotValidation
    LANE unit
    SOURCES EcsSkinningSnapshotValidation/main.cpp
    LIBS
        RVX::AnimationSceneAdapters
        RVX::RenderExtraction
    TAGS subsystem.render subsystem.scene subsystem.ecs subsystem.animation suite.skinning
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsSceneOrchestrationValidation
    LANE unit
    SOURCES EcsSceneOrchestrationValidation/main.cpp
    LIBS RVX::Scene
    TAGS subsystem.scene subsystem.ecs
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsSceneSpawnTransactionValidation
    LANE unit
    SOURCES EcsSceneSpawnTransactionValidation/main.cpp
    LIBS RVX::Scene
    TAGS subsystem.scene subsystem.ecs
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsCameraServiceValidation
    LANE unit
    SOURCES EcsCameraServiceValidation/main.cpp
    LIBS RVX::World
    TAGS subsystem.world subsystem.scene subsystem.ecs suite.camera
    TIMEOUT 30
)

rvx_add_gtest(
    NAME WorldEcsAuthorityValidation
    LANE unit
    SOURCES WorldEcsAuthorityValidation/main.cpp
    LIBS RVX::World
    TAGS subsystem.world subsystem.scene subsystem.ecs suite.authority
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsFrozenSceneBridgeValidation
    LANE unit
    SOURCES EcsFrozenSceneBridgeValidation/main.cpp
    LIBS RVX::RenderExtraction
    TAGS subsystem.render subsystem.scene subsystem.ecs
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsFrameExtractionValidation
    LANE unit
    SOURCES EcsFrameExtractionValidation/main.cpp
    LIBS RVX::RenderExtraction
    TAGS subsystem.render subsystem.scene subsystem.ecs
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsFeatureSnapshotValidation
    LANE unit
    SOURCES EcsFeatureSnapshotValidation/main.cpp
    LIBS RVX::RenderExtraction
    TAGS subsystem.render subsystem.scene subsystem.ecs suite.feature
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsModelBatchValidation
    LANE unit
    SOURCES EcsModelBatchValidation/main.cpp
    LIBS RVX::ResourceSceneAdapters
    TAGS subsystem.resource subsystem.scene subsystem.ecs
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsSceneAssetLoadCoordinatorValidation
    LANE unit
    SOURCES EcsSceneAssetLoadCoordinatorValidation/main.cpp
    LIBS
        RVX::Core
        RVX::ResourceRuntime
        RVX::ResourceSceneAdapters
        RVX::Scene
    TAGS subsystem.resource subsystem.scene subsystem.ecs
    TIMEOUT 30
)

if(TARGET RVX_SampleCommon)
    rvx_add_gtest(
        NAME EcsSampleModelLoaderValidation
        LANE unit
        SOURCES EcsSampleModelLoaderValidation/main.cpp
        LIBS
            RVX::SampleCommon
            RVX::Scene
        TAGS product.samples subsystem.resource subsystem.scene subsystem.ecs
        TIMEOUT 30
    )
endif()

rvx_add_gtest(
    NAME EcsEnvironmentLoadCoordinatorValidation
    LANE unit
    SOURCES EcsEnvironmentLoadCoordinatorValidation/main.cpp
    LIBS
        RVX::AssetImport
        RVX::Core
        RVX::ResourceRuntime
        RVX::ResourceSceneAdapters
        RVX::Scene
    TAGS subsystem.resource subsystem.scene subsystem.ecs suite.environment
    TIMEOUT 30
)

if(TARGET RVX_SampleCommon)
    rvx_add_gtest(
        NAME EcsSampleEnvironmentLoaderValidation
        LANE unit
        SOURCES
            EcsSampleEnvironmentLoaderValidation/main.cpp
            ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Scenes/AuthoredLivingRoomSample.cpp
        INCLUDES
            ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples
        LIBS
            RVX::AssetImport
            RVX::Core
            RVX::SampleCommon
        TAGS product.samples subsystem.resource subsystem.scene subsystem.ecs suite.environment
        TIMEOUT 30
    )
endif()

if(TARGET RVX_SampleCommon)
    rvx_add_gtest(
        NAME EcsSampleAnimationLoaderValidation
        LANE unit
        SOURCES EcsSampleAnimationLoaderValidation/main.cpp
        LIBS
            RVX::Core
            RVX::SampleCommon
        TAGS product.samples subsystem.resource subsystem.scene subsystem.ecs subsystem.animation
        TIMEOUT 30
    )
endif()

rvx_add_gtest(
    NAME EcsDynamicBufferValidation
    LANE unit
    SOURCES EcsDynamicBufferValidation/main.cpp
    LIBS RVX::ECS
    TAGS subsystem.ecs suite.storage
    TIMEOUT 30
)

rvx_add_gtest(
    NAME EcsSharedDataValidation
    LANE unit
    SOURCES EcsSharedDataValidation/main.cpp
    LIBS RVX::ECS
    TAGS subsystem.ecs suite.storage
    TIMEOUT 30
)

rvx_add_gtest(
    NAME RuntimeServicesValidation
    LANE unit
    SOURCES RuntimeServicesValidation/main.cpp
    LIBS RVX::Core RVX::RuntimeServices
    TIMEOUT 30
)

if(TARGET RVX::DebugTools)
    rvx_add_gtest(
        NAME MemoryTrackerValidation
        LANE unit
        SOURCES MemoryTrackerValidation/main.cpp
                MemoryTrackerValidation/DualLink.cpp
        LIBS RVX::Core RVX::DebugTools
        TIMEOUT 30
    )
endif()

rvx_add_gtest(
    NAME BehaviorTreeValidation
    LANE unit
    SOURCES BehaviorTreeValidation/main.cpp
    LIBS RVX::AI
    TIMEOUT 30
)

rvx_add_gtest(
    NAME CoreDebugConfigValidation
    LANE unit
    SOURCES CoreDebugConfigValidation/main.cpp
    LIBS RVX::Core
    DEFINES $<$<CONFIG:Debug>:RVX_EXPECT_DEBUG_CONFIG=1>
    TIMEOUT 30
)

rvx_add_gtest(
    NAME CorePathValidation
    LANE unit
    SOURCES CorePathValidation/main.cpp
    LIBS RVX::Core
    TIMEOUT 30
)

rvx_add_gtest(
    NAME StartupTimelineValidation
    LANE unit
    SOURCES StartupTimelineValidation/main.cpp
    LIBS RVX::Core
    TAGS trait.diagnostics suite.startup
    TIMEOUT 30
)

if(TARGET RVX_SampleCommon)
    rvx_add_gtest(
        NAME ModelCameraFramingValidation
        LANE unit
        SOURCES ModelCameraFramingValidation/main.cpp
        LIBS RVX::SampleCommon
        TAGS product.samples suite.assets
        TIMEOUT 30
    )
endif()

rvx_add_gtest(
    NAME RenderContractsValidation
    LANE unit
    SOURCES RenderContractsValidation/main.cpp
            RenderContractsValidation/RenderWorkBudgetTests.cpp
            RenderContractsValidation/TransparentTemporalPolicyTests.cpp
            RenderContractsValidation/TransmissionProjectionTests.cpp
            RenderContractsValidation/TransmissionFootprintTests.cpp
    LIBS RVX::Core RVX::RenderContracts RVX::RenderExtraction
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/RenderContracts/Private
    TIMEOUT 60
)

rvx_add_gtest(
    NAME RenderViewHistoryValidation
    LANE unit
    SOURCES RenderViewHistoryValidation/main.cpp
    LIBS RVX::RenderContracts RVX_RenderRuntimeCore
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
    TAGS subsystem.render suite.render-history
    TIMEOUT 30
)

rvx_add_gtest(
    NAME RenderPolicyValidation
    LANE unit
    SOURCES RenderPolicyValidation/main.cpp
    LIBS RVX::RenderFoundation
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
    TAGS suite.render-policy
    TIMEOUT 30
)

rvx_add_gtest(
    NAME RenderVisibilityValidation
    LANE unit
    SOURCES RenderVisibilityValidation/main.cpp
    LIBS RVX::RenderFoundation
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
    TAGS suite.visibility
    TIMEOUT 30
)

rvx_add_gtest(
    NAME GPUSceneValidation
    LANE unit
    SOURCES GPUSceneValidation/main.cpp
    LIBS RVX::RenderFoundation
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
    TAGS suite.gpu-scene
    TIMEOUT 30
)

rvx_add_gtest(
    NAME GPUSceneSchemaValidation
    LANE unit
    SOURCES GPUSceneSchemaValidation/main.cpp
    LIBS RVX::RenderFoundation
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
    DEFINES RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    TAGS suite.gpu-scene
    TIMEOUT 30
)

rvx_add_gtest(
    NAME GPUSceneUploadValidation
    LANE unit
    SOURCES GPUSceneUploadValidation/main.cpp
    LIBS RVX::RenderFoundation
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
    TAGS suite.gpu-scene
    TIMEOUT 30
)

rvx_add_gtest(
    NAME RenderDrawPacketValidation
    LANE unit
    SOURCES RenderDrawPacketValidation/main.cpp
    LIBS RVX::RenderFoundation
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
    TIMEOUT 30
)

rvx_add_gtest(
    NAME RenderDrawPlanValidation
    LANE unit
    SOURCES RenderDrawPlanValidation/main.cpp
    LIBS RVX::RenderFoundation
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
    TAGS subsystem.render suite.draw-plan
    TIMEOUT 30
)

rvx_add_gtest(
    NAME RenderDrawPacketCacheValidation
    LANE unit
    SOURCES RenderDrawPacketCacheValidation/main.cpp
    LIBS RVX::RenderFoundation
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
    TIMEOUT 30
)

rvx_add_gtest(
    NAME RenderConcurrencyValidation
    LANE unit
    SOURCES RenderConcurrencyValidation/main.cpp
    LIBS
        RVX::Core
        RVX::RenderContracts
        RVX_RenderRuntimeCore
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
    TIMEOUT 60
)

rvx_add_gtest(
    NAME RenderExecutorValidation
    LANE unit
    SOURCES RenderExecutorValidation/main.cpp
    LIBS
        RVX_RenderTestSupport
        RVX_RenderRuntimeCore
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
    TIMEOUT 60
)

rvx_add_gtest(
    NAME JobGraphValidation
    LANE unit
    SOURCES JobGraphValidation/main.cpp
    LIBS RVX::Core
    TIMEOUT 30
)

if(APPLE AND RVX_ENABLE_METAL)
    rvx_add_gtest(
        NAME MetalFrameSlotsValidation
        LANE unit
        SOURCES NativeRenderLifecycleValidation/MetalFrameSlots.cpp
        INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/RHI_Metal/Private
        TIMEOUT 30
    )
endif()

rvx_add_gtest(
    NAME RHIContractValidation
    LANE unit
    SOURCES RHIContractValidation/main.cpp
    LIBS RVX::RHI
    DEFINES RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    TIMEOUT 30
)

rvx_add_gtest(
    NAME MeshPassProcessorValidation
    LANE unit
    SOURCES MeshPassProcessorValidation/main.cpp
    LIBS RVX::RenderFoundation
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
    TIMEOUT 30
)

rvx_add_gtest(
    NAME RenderInstanceBatchPlanValidation
    LANE unit
    SOURCES RenderInstanceBatchPlanValidation/main.cpp
    LIBS RVX::RenderFoundation
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
    TIMEOUT 60
)

rvx_add_gtest(
    NAME RHIConformanceValidation
    LANE unit
    SOURCES RHIConformanceValidation/main.cpp
    LIBS RVX::RHI
    TIMEOUT 30
)

rvx_add_gtest(
    NAME RHIPipelineValidation
    LANE unit
    SOURCES RHIPipelineValidation/main.cpp
    LIBS RVX::RHI
    DEFINES RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    TIMEOUT 30
)

rvx_add_gtest(
    NAME RenderSubmissionValidation
    LANE unit
    SOURCES RenderSubmissionValidation/main.cpp
    LIBS
        RVX::RenderFoundation
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
    DEFINES RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    TIMEOUT 30
)

rvx_add_gtest(
    NAME RenderLifetimeCutoverValidation
    LANE unit
    SOURCES RenderLifetimeCutoverValidation/main.cpp
    LIBS
        RVX::RenderGraph
        RVX::RHI
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
    TIMEOUT 30
)

if(TARGET RVX_SampleCommon)
    rvx_add_gtest(
        NAME SampleCLIValidation
        LANE unit
        SOURCES SampleCLIValidation/main.cpp
                SampleCLIValidation/ShowcaseGpuPassReportTests.cpp
        LIBS RVX::SampleCommon
        TIMEOUT 30
    )
    if(Python3_FOUND)
        rvx_add_validation_test(
            NAME Gfx25CandidateRunIsolationSelfTest
            LANE unit
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Scripts/test_gfx25_candidate_runs.py
            BUILD_TARGETS SampleCLIValidation
            TAGS product.samples trait.contract
            TIMEOUT 30
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        )
    endif()
endif()

if(TARGET RVX_SampleCommon)
    rvx_add_gtest(
        NAME SampleRenderPathPolicyValidation
        LANE unit
        SOURCES SampleRenderPathPolicyValidation/main.cpp
        LIBS RVX::SampleCommon
        TAGS product.samples suite.render-policy
        TIMEOUT 30
    )
endif()

if(TARGET RVX_SampleCommon)
    rvx_add_gtest(
        NAME SampleRegistryValidation
        LANE unit
        SOURCES SampleRegistryValidation/main.cpp
        LIBS RVX::SampleCommon
        TAGS product.samples
        TIMEOUT 30
    )
endif()

if(TARGET RVX_SampleCommon)
    rvx_add_gtest(
        NAME SampleManifestValidation
        LANE unit
        SOURCES SampleManifestValidation/main.cpp
        LIBS RVX::SampleCommon
        DEFINES RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        TAGS product.samples suite.contracts
        TIMEOUT 30
    )
endif()

if(TARGET RVX_SampleCommon)
    rvx_add_gtest(
        NAME SampleAssetCatalogValidation
        LANE unit
        SOURCES SampleAssetCatalogValidation/main.cpp
        LIBS RVX::AssetImport RVX::SampleCommon
        TAGS product.samples suite.assets
        TIMEOUT 30
    )
    target_compile_definitions(SampleAssetCatalogValidation PRIVATE
        RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

    if(RVX_ENABLE_EXTERNAL_ASSET_TESTS)
        if(NOT RVX_EXTERNAL_TEST_ASSET_ROOT)
            message(FATAL_ERROR
                "RVX_ENABLE_EXTERNAL_ASSET_TESTS requires RVX_EXTERNAL_TEST_ASSET_ROOT")
        endif()
        cmake_path(ABSOLUTE_PATH RVX_EXTERNAL_TEST_ASSET_ROOT
            NORMALIZE OUTPUT_VARIABLE RVX_EXTERNAL_CATALOG_ROOT)
        file(TO_CMAKE_PATH "${RVX_EXTERNAL_CATALOG_ROOT}"
            RVX_EXTERNAL_CATALOG_ROOT_CMAKE_PATH)
        rvx_add_gtest(
            NAME ExternalAssetCatalogValidation
            LANE qualification
            SOURCES ExternalAssetCatalogValidation/main.cpp
            LIBS RVX::SampleCommon
            DEFINES
                RVX_EXTERNAL_TEST_ASSET_ROOT="${RVX_EXTERNAL_CATALOG_ROOT_CMAKE_PATH}"
            TAGS product.samples trait.external-assets suite.assets
            TIMEOUT 120
        )
    endif()

    # GFX17 receipt predicates are ordinary deterministic unit coverage. The
    # native qualification suite owns the sole suite.gfx17-vfx label.
    rvx_add_gtest(
        NAME ParticleVfxSampleValidation
        LANE unit
        SOURCES ParticleVfxSampleValidation/main.cpp
        LIBS RVX::SampleCommon
        TAGS product.samples subsystem.particle suite.particle-vfx
        TIMEOUT 30
    )
    # GFX18 receipt predicates and immutable sample metadata are ordinary
    # deterministic unit coverage.  The native qualification matrix owns the
    # sole GFX18 water qualification tag, so this target deliberately carries only
    # a distinct, non-qualification tag.
    if(TARGET RVX_Gfx18SampleScenarios)
        rvx_add_gtest(
            NAME WaterSurfaceSampleValidation
            LANE unit
            SOURCES WaterSurfaceSampleValidation/main.cpp
            LIBS RVX::Gfx18SampleScenarios RVX::SampleCommon RVX::ResourceRuntime
            INCLUDES ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples
            TAGS product.samples subsystem.water suite.water-sample
            TIMEOUT 30
        )
    endif()
endif()

rvx_add_gtest(
    NAME RenderGraphValidation
    LANE unit
    SOURCES RenderGraphValidation/main.cpp
    LIBS RVX::RenderGraph
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
    TIMEOUT 120
)

rvx_add_gtest(
    NAME RenderFeatureValidation
    LANE unit
    SOURCES RenderFeatureValidation/main.cpp
    LIBS RVX::RenderComposition
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
    TAGS subsystem.render suite.feature
    TIMEOUT 30
)

rvx_add_gtest(
    NAME HybridRayTracingPolicyValidation
    LANE unit
    SOURCES HybridRayTracingPolicyValidation/main.cpp
    LIBS RVX::RenderRayTracing
    TAGS subsystem.render subsystem.ray-tracing suite.contract
    TIMEOUT 30
)

rvx_add_gtest(
    NAME TranslucencyFramePlanValidation
    LANE unit
    SOURCES TranslucencyFramePlanValidation/main.cpp
    LIBS RVX::RenderFoundation
    TAGS subsystem.render subsystem.translucency suite.contract
    TIMEOUT 30
)

rvx_add_gtest(
    NAME RayTracingSceneLifecycleValidation
    LANE unit
    SOURCES RayTracingSceneLifecycleValidation/main.cpp
    LIBS RVX::RenderRayTracing
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
    TAGS subsystem.render subsystem.ray-tracing suite.contract
    TIMEOUT 30
)

rvx_add_gtest(
    NAME ParticleRenderValidation
    LANE unit
    SOURCES ParticleRenderValidation/main.cpp
    LIBS RVX::RenderParticles
    TAGS subsystem.render subsystem.particle
    TIMEOUT 30
)

rvx_add_gtest(
    NAME WaterValidation
    LANE unit
    SOURCES WaterValidation/main.cpp
    LIBS RVX::Water
    DEFINES RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    TAGS subsystem.water subsystem.scene suite.water
    TIMEOUT 30
)

rvx_add_gtest(
    NAME WaterRenderValidation
    LANE unit
    SOURCES WaterRenderValidation/main.cpp
    LIBS RVX::RenderWater
    DEFINES RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    TAGS subsystem.render subsystem.water suite.water
    TIMEOUT 30
)

rvx_add_gtest(
    NAME RenderResourceRuntimeValidation
    LANE unit
    SOURCES RenderResourceRuntimeValidation/main.cpp
            RenderResourceRuntimeValidation/WorkRetirementTests.cpp
    LIBS
        RVX::Core
        RVX::RHI
        RVX::RenderContracts
        RVX_RenderRuntimeCore
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
        ${CMAKE_SOURCE_DIR}/Source/Runtime/RenderContracts/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/RHI/Include
    TIMEOUT 120
)

rvx_add_gtest(
    NAME ImageCompareValidation
    LANE unit
    SOURCES ImageCompareValidation/main.cpp
    LIBS
        RVX_TestCommon
    INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}
    TIMEOUT 30
)

rvx_add_gtest(
    NAME HDRTextureLoaderValidation
    LANE unit
    SOURCES HDRTextureLoaderValidation/main.cpp
    LIBS
        RVX::AssetImport
        RVX::Core
        RVX::ResourceRuntime
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/ResourceRuntime/Include
    TIMEOUT 120
)

rvx_add_gtest(
    NAME ShaderCompilerValidation
    LANE unit
    SOURCES ShaderCompilerValidation/main.cpp
    LIBS
        RVX::Core
        RVX::ShaderCompiler
        RVX::RHI
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Developer/ShaderCompiler/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/RHI/Include
    DEFINES RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    TIMEOUT 120
)

rvx_add_gtest(
    NAME ShaderArtifactValidation
    LANE unit
    SOURCES ShaderArtifactValidation/main.cpp
    LIBS
        RVX::Core
        RVX::RHI
        RVX::ShaderContracts
        RVX::ShaderRuntime
    TAGS subsystem.render suite.shader-artifact
    TIMEOUT 30
)

rvx_add_gtest(
    NAME ShaderProgramCatalogValidation
    LANE unit
    SOURCES ShaderProgramCatalogValidation/main.cpp
    LIBS
        RVX::Core
        RVX::ShaderCompiler
        RVX::ShaderContracts
        RVX::AssetPipeline
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Tests
    DEFINES RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    TAGS subsystem.render suite.shader-artifact
    TIMEOUT 60
)

rvx_add_gtest(
    NAME PipelineCacheValidation
    LANE unit
    SOURCES PipelineCacheValidation/main.cpp
    LIBS
        RVX::RenderComposition
        RVX::Core
        RVX::RenderFoundation
        RVX::RenderLighting
        RVX::RHI
        RVX::ShaderContracts
        RVX::AssetPipeline
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Tests
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
        ${CMAKE_SOURCE_DIR}/Source/Runtime/RHI/Include
    DEFINES RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    TIMEOUT 120
)

rvx_add_gtest(
    NAME GPUUploadServiceValidation
    LANE unit
    SOURCES GPUUploadServiceValidation/main.cpp
    LIBS
        RVX::Core
        RVX::RHI
        RVX::RenderContracts
        RVX::RenderFoundation
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
        ${CMAKE_SOURCE_DIR}/Source/Runtime/RenderContracts/Include
    TIMEOUT 120
)

rvx_add_gtest(
    NAME GPUDrivenValidation
    LANE unit
    SOURCES GPUDrivenValidation/main.cpp
    LIBS
        RVX::Core
        RVX::RHI
        RVX::RenderContracts
        RVX::RenderFoundation
        RVX::ShaderCompiler
        RVX::ShaderContracts
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Tests
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
        ${CMAKE_SOURCE_DIR}/Source/Runtime/RenderContracts/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/RHI/Include
        ${CMAKE_SOURCE_DIR}/Source/Developer/ShaderCompiler/Include
    TIMEOUT 120
)

rvx_add_gtest(
    NAME SkeletalAssetPipelineValidation
    LANE unit
    SOURCES SkeletalAssetPipelineValidation/main.cpp
    LIBS
        RVX::AssetImport
        RVX::Core
        RVX::ResourceRuntime
        RVX::AssetPipeline
    TAGS subsystem.resource subsystem.animation suite.gltf
    TIMEOUT 120
)

rvx_add_gtest(
    NAME AnimationResourceValidation
    LANE unit
    SOURCES AnimationResourceValidation/main.cpp
    LIBS
        RVX::Core
        RVX::ResourceRuntime
    TAGS subsystem.resource subsystem.animation suite.cooked
    TIMEOUT 120
)

rvx_add_gtest(
    NAME AnimationRootMotionDerivationValidation
    LANE unit
    SOURCES AnimationRootMotionDerivationValidation/main.cpp
    LIBS
        RVX::Core
        RVX::ResourceRuntime
        RVX::AssetPipeline
    DEFINES
        RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    TAGS product.tools subsystem.resource subsystem.animation suite.root-motion
    TIMEOUT 120
)

rvx_add_gtest(
    NAME RenderResourceReplacementValidation
    LANE unit
    SOURCES RenderResourceReplacementValidation/main.cpp
    LIBS
        RVX::Core
        RVX::RHI
        RVX::RenderContracts
        RVX_RenderRuntimeCore
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
        ${CMAKE_SOURCE_DIR}/Source/Runtime/RenderContracts/Include
    TAGS subsystem.render subsystem.resource
    TIMEOUT 30
)

rvx_add_gtest(
    NAME RenderIncrementalSceneScaleValidation
    LANE unit
    SOURCES RenderIncrementalSceneScaleValidation/main.cpp
    LIBS RVX::RenderFoundation
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
    TAGS trait.performance
    TIMEOUT 180
)

rvx_add_gtest(
    NAME RenderSceneUpdateQueueValidation
    LANE unit
    SOURCES RenderSceneUpdateQueueValidation/main.cpp
    LIBS
        RVX::Core
        RVX::RenderContracts
        RVX_RenderRuntimeCore
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/RenderContracts/Include
    TIMEOUT 30
)

rvx_add_gtest(
    NAME RenderSceneRevisionValidation
    LANE unit
    SOURCES RenderSceneRevisionValidation/main.cpp
    LIBS
        RVX::Core
        RVX::RenderContracts
        RVX::RenderExtraction
        RVX::RenderFoundation
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/RenderContracts/Include
    TIMEOUT 30
)

rvx_add_gtest(
    NAME MaterialSystemValidation
    LANE unit
    SOURCES
        MaterialSystemValidation/main.cpp
        Common/RenderRuntimeTestHarness.cpp
    LIBS
        RVX::Core
        RVX::RenderFoundation
        RVX::ResourceRuntime
        RVX::RHI
        RVX::Scene
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Tests
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
        ${CMAKE_SOURCE_DIR}/Source/Runtime/ResourceRuntime/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/RHI/Include
    TIMEOUT 120
)

rvx_add_gtest(
    NAME ClusteredLightingValidation
    LANE unit
    SOURCES ClusteredLightingValidation/main.cpp
    LIBS
        RVX::Core
        RVX::RenderFoundation
        RVX::RHI
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/RHI/Include
    TIMEOUT 120
)

rvx_add_gtest(
    NAME LightingFramePlanValidation
    LANE unit
    SOURCES LightingFramePlanValidation/main.cpp
    LIBS
        RVX::Core
        RVX::RenderFoundation
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
    TAGS subsystem.render subsystem.lighting suite.contract
    TIMEOUT 30
)

rvx_add_gtest(
    NAME FroxelVolumetricLightingValidation
    LANE unit
    SOURCES FroxelVolumetricLightingValidation/main.cpp
    LIBS RVX::Core RVX::RenderLighting
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
    TAGS subsystem.render subsystem.lighting suite.contract
    TIMEOUT 30
)

rvx_add_gtest(
    NAME LocalShadowRenderValidation
    LANE unit
    SOURCES LocalShadowRenderValidation/main.cpp
    LIBS RVX::Core RVX::RenderFoundation
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
    TAGS subsystem.render subsystem.lighting suite.contract
    TIMEOUT 30
)

rvx_add_gtest(
    NAME LocalShadowAtlasValidation
    LANE unit
    SOURCES LocalShadowAtlasValidation/main.cpp
    LIBS RVX::Core RVX::RenderFoundation
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
    TAGS subsystem.render subsystem.lighting suite.contract
    TIMEOUT 30
)

rvx_add_gtest(
    NAME LocalShadowPassValidation
    LANE unit
    SOURCES LocalShadowPassValidation/main.cpp
            LocalShadowPassValidation/StaticLocalShadowCache.cpp
    LIBS RVX::Core RVX::RenderLighting
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
             ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
    TAGS subsystem.render subsystem.lighting suite.contract
    TIMEOUT 30
)

rvx_add_gtest(
    NAME ReflectionProbeValidation
    LANE unit
    SOURCES ReflectionProbeValidation/main.cpp
    LIBS RVX::Core RVX::RenderFoundation
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
    TAGS subsystem.render subsystem.reflection suite.contract
    TIMEOUT 30
)

rvx_add_gtest(
    NAME HiZReflectionValidation
    LANE unit
    SOURCES HiZReflectionValidation/main.cpp
    LIBS
        RVX::Core
        RVX::RenderFoundation
        RVX::RenderPostProcess
    INCLUDES ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
    TAGS subsystem.render subsystem.reflection suite.contract
    TIMEOUT 30
)

rvx_add_gtest(
    NAME UIValidation
    LANE unit
    SOURCES UIValidation/main.cpp
    LIBS
        RVX::Core
        RVX::RHI
        RVX::RenderSurface
        RVX::UI
    TIMEOUT 120
)

rvx_add_gtest(
    NAME UIRenderPacketValidation
    LANE unit
    SOURCES UIRenderPacketValidation/main.cpp
    LIBS RVX::RenderContracts
    TIMEOUT 30
)

rvx_add_gtest(
    NAME AudioResourceValidation
    LANE unit
    SOURCES AudioResourceValidation/main.cpp
    LIBS
        RVX::AssetImport
        RVX::Core
        RVX::ResourceRuntime
    TIMEOUT 120
)

rvx_add_gtest(
    NAME ResourceDiagnosticsViewValidation
    LANE unit
    SOURCES ResourceDiagnosticsViewValidation/main.cpp
    LIBS
        RVX::Core
        RVX::ResourceRuntime
    TAGS subsystem.resource trait.diagnostics
    TIMEOUT 30
)

rvx_add_gtest(
    NAME ResourceRuntimePolicyValidation
    LANE unit
    SOURCES ResourceRuntimePolicyValidation/main.cpp
            ResourceRuntimePolicyValidation/TextureBudgetTests.cpp
    INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}
    LIBS
        RVX::Core
        RVX::ResourceRuntime
        RVX::ShaderContracts
    TIMEOUT 120
)

rvx_add_gtest(
    NAME ResourceLoaderCatalogValidation
    LANE unit
    SOURCES ResourceLoaderCatalogValidation/main.cpp
    LIBS
        RVX::AssetContracts
        RVX::ResourceRuntime
    TAGS subsystem.resource suite.loader-catalog
    TIMEOUT 30
)

rvx_add_gtest(
    NAME ResourceSourceValidation
    LANE unit
    SOURCES ResourceSourceValidation/main.cpp
    LIBS
        RVX::AssetImport
        RVX::EngineDevelopmentComposition
        RVX::ResourceRuntime
        RVX::ResourceSource
    TAGS subsystem.resource suite.source-composition
    TIMEOUT 60
)

rvx_add_gtest(
    NAME ResourceLoadOperationValidation
    LANE unit
    SOURCES ResourceLoadOperationValidation/main.cpp
    LIBS
        RVX::Core
        RVX::ResourceRuntime
    TAGS subsystem.resource trait.async
    TIMEOUT 30
)

rvx_add_gtest(
    NAME ResourceLoadedAcquireValidation
    LANE unit
    SOURCES ResourceLoadedAcquireValidation/main.cpp
    LIBS
        RVX::Core
        RVX::ResourceRuntime
    TAGS subsystem.resource trait.concurrency
    TIMEOUT 30
)

rvx_add_gtest(
    NAME CookManifestValidation
    LANE unit
    SOURCES CookManifestValidation/main.cpp
    INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}
    LIBS
        RVX::Core
        RVX::ResourceRuntime
    TAGS subsystem.resource suite.cook
    TIMEOUT 30
)

rvx_add_gtest(
    NAME ResourcePreparedLoadingValidation
    LANE unit
    SOURCES ResourcePreparedLoadingValidation/main.cpp
    LIBS
        RVX::AssetImport
        RVX::Core
        RVX::ResourceRuntime
    TAGS subsystem.resource trait.async
    TIMEOUT 60
)

rvx_add_gtest(
    NAME ResourceRetirementLedgerValidation
    LANE unit
    SOURCES ResourceRetirementLedgerValidation/main.cpp
    LIBS
        RVX::Core
        RVX::ResourceRuntime
    TAGS subsystem.resource suite.retirement
    TIMEOUT 30
)

rvx_add_gtest(
    NAME MaterialInstanceResourceValidation
    LANE unit
    SOURCES MaterialInstanceResourceValidation/main.cpp
    LIBS
        RVX::Core
        RVX::ResourceRuntime
        RVX::Scene
    TAGS subsystem.resource suite.material
    TIMEOUT 30
)

rvx_add_gtest(
    NAME SceneAssetStreamingValidation
    LANE unit
    SOURCES SceneAssetStreamingValidation/main.cpp
    LIBS RVX::AssetImport RVX::Core RVX::ResourceRuntime RVX::ResourceSource
    DEFINES RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    TAGS subsystem.resource suite.streaming
    TIMEOUT 30
)

rvx_add_gtest(
    NAME CookedModelProductValidation
    LANE unit
    SOURCES CookedModelProductValidation/main.cpp
            CookedModelProductValidation/VirtualGeometry.cpp
            CookedModelProductValidation/VirtualGeometryMeshStream.cpp
    INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}
    LIBS RVX::AssetImport RVX::Core RVX::ResourceRuntime RVX::AssetPipeline
    DEFINES RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    TAGS subsystem.resource suite.cook suite.model
    TIMEOUT 120
)

rvx_add_gtest(
    NAME CookedMaterialArtifactValidation
    LANE unit
    SOURCES CookedMaterialArtifactValidation/main.cpp
    LIBS RVX::Core RVX::ResourceRuntime
    TAGS subsystem.resource suite.cook suite.material
    TIMEOUT 30
)

rvx_add_gtest(
    NAME CookedParticleEffectArtifactValidation
    LANE unit
    SOURCES CookedParticleEffectArtifactValidation/main.cpp
    LIBS RVX::Core RVX::ResourceRuntime
    TAGS subsystem.particle subsystem.resource suite.cook trait.artifact
    TIMEOUT 30
)

rvx_add_gtest(
    NAME CookedMaterialLoaderValidation
    LANE unit
    SOURCES CookedMaterialLoaderValidation/main.cpp
    LIBS RVX::Core RVX::ResourceRuntime
    TAGS subsystem.resource suite.cook suite.material
    TIMEOUT 30
)

if(RVX_ENABLE_FBX)
    rvx_add_gtest(
        NAME FBXImporterValidation
        LANE unit
        SOURCES FBXImporterValidation/main.cpp
        LIBS RVX::AssetImport RVX::AssetPipeline RVX::Core RVX::Geometry
        DEFINES RVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        TAGS subsystem.resource suite.fbx trait.source-import
        TIMEOUT 120
    )
endif()

rvx_add_gtest(
    NAME EnvironmentPreparedLoadingValidation
    LANE unit
    SOURCES EnvironmentPreparedLoadingValidation/main.cpp
    LIBS
        RVX::Core
        RVX::AssetImport
        RVX::ResourceRuntime
    TAGS subsystem.resource suite.environment trait.async
    TIMEOUT 120
)

rvx_add_gtest(
    NAME ResourceViewCacheValidation
    LANE unit
    SOURCES ResourceViewCacheValidation/main.cpp
    LIBS
        RVX::Core
        RVX::RHI
        RVX::RenderGraph
    INCLUDES
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Include
        ${CMAKE_SOURCE_DIR}/Source/Runtime/Render/Private
        ${CMAKE_SOURCE_DIR}/Source/Runtime/RHI/Include
    TIMEOUT 120
)

if(RVX_ENABLE_GFX24_QUALIFICATION)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)

    # This target has no generated binary: it owns the immutable Python
    # contract inputs so suite builds fail if any validator source is absent.
    add_custom_target(RenderQualityMetricsValidation
        DEPENDS
            "${CMAKE_SOURCE_DIR}/Scripts/check_render_quality_bundle.py"
            "${CMAKE_SOURCE_DIR}/Scripts/check_render_quality_performance.py"
            "${CMAKE_SOURCE_DIR}/Scripts/check_render_quality_series.py"
            "${CMAKE_SOURCE_DIR}/Scripts/render_quality_golden.py"
            "${CMAKE_SOURCE_DIR}/Scripts/render_quality_performance_baseline.py"
            "${CMAKE_SOURCE_DIR}/Scripts/run_render_quality_performance_calibration.ps1"
            "${CMAKE_SOURCE_DIR}/Scripts/test_render_quality_qualification.py"
    )
    rvx_register_module_target(
        TARGET RenderQualityMetricsValidation
        MODULE Tests
        INFRASTRUCTURE
    )

    # Keep the cross-backend evidence comparator independently discoverable in
    # the Unit lane. It validates only hermetic fixture evidence; native
    # raster capture remains owned by the required GFX24 suites.
    add_custom_target(RenderQualityCrossBackendValidation
        DEPENDS
            "${CMAKE_SOURCE_DIR}/Scripts/check_render_quality_bundle.py"
            "${CMAKE_SOURCE_DIR}/Scripts/check_render_quality_series.py"
            "${CMAKE_SOURCE_DIR}/Scripts/compare_render_quality_backends.py"
            "${CMAKE_SOURCE_DIR}/Scripts/test_render_quality_cross_backend.py"
            "${CMAKE_SOURCE_DIR}/Scripts/test_render_quality_qualification.py"
            "${CMAKE_SOURCE_DIR}/Tests/RenderQuality/Policies/cross-backend-visual-policy-v1.json"
            "${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Manifests/renderverse-samples.json"
    )
    rvx_register_module_target(
        TARGET RenderQualityCrossBackendValidation
        MODULE Tests
        INFRASTRUCTURE
    )

    rvx_add_gtest(
        NAME RenderQualityLabSampleValidation
        LANE unit
        SOURCES RenderQualityLabSampleValidation/main.cpp
        LIBS
            RVX::Gfx24SampleScenarios
            RVX::SampleCommon
            RVX::SampleScenarioContracts
            RVX::Engine
        INCLUDES ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples
        TAGS product.samples subsystem.render trait.contract suite.gfx24-qualification
        SUITE gfx24-qualification
        TIMEOUT 30
    )
    # The Scenario target deliberately keeps its public module include roots
    # private.  The unit test includes the scenario header directly, so mirror
    # that audited contract surface without widening the scenario target.
    rvx_apply_scenario_contract_include_roots(
        RenderQualityLabSampleValidation
        RVX_AssetContracts
        RVX_Core
        RVX_ECS
        RVX_Geometry
        Particle
        RVX_Physics
        RVX_RenderContracts
        RVX_ResourceRuntime
        RVX_ResourceSceneAdapters
        RVX_Scene
        RVX_Water
        RVX_World
    )

    # Discover every Python case instead of one subprocess-heavy CTest.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/Scripts/test_render_quality_qualification.py")
    execute_process(
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/Scripts/test_render_quality_qualification.py"
            --list-tests
        RESULT_VARIABLE _rvx_quality_discovery_result
        OUTPUT_VARIABLE _rvx_quality_test_inventory
        ERROR_VARIABLE _rvx_quality_discovery_error
        OUTPUT_STRIP_TRAILING_WHITESPACE
        TIMEOUT 20)
    if(NOT "${_rvx_quality_discovery_result}" STREQUAL "0")
        message(FATAL_ERROR "Render quality unit discovery failed: ${_rvx_quality_discovery_error}")
    endif()
    string(JSON _rvx_quality_test_count LENGTH "${_rvx_quality_test_inventory}")
    if(_rvx_quality_test_count LESS 1)
        message(FATAL_ERROR "Render quality unit discovery returned zero tests")
    endif()
    math(EXPR _rvx_quality_last_test "${_rvx_quality_test_count} - 1")
    foreach(_rvx_quality_test_index RANGE 0 ${_rvx_quality_last_test})
        string(JSON _rvx_quality_test GET "${_rvx_quality_test_inventory}" ${_rvx_quality_test_index})
        if(NOT _rvx_quality_test MATCHES "^[A-Za-z0-9_.]+$")
            message(FATAL_ERROR "Invalid discovered Python test: ${_rvx_quality_test}")
        endif()
        rvx_add_validation_test(
        LANE unit
        NAME RenderQualityMetricsValidationSelfTest.${_rvx_quality_test}
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/Scripts/test_render_quality_qualification.py
            -v ${_rvx_quality_test}
        BUILD_TARGETS RenderQualityMetricsValidation
        REQUIRED_FILES
            ${CMAKE_SOURCE_DIR}/Scripts/check_render_quality_bundle.py
            ${CMAKE_SOURCE_DIR}/Scripts/check_render_quality_performance.py
            ${CMAKE_SOURCE_DIR}/Scripts/check_render_quality_series.py
            ${CMAKE_SOURCE_DIR}/Scripts/render_quality_golden.py
            ${CMAKE_SOURCE_DIR}/Scripts/render_quality_performance_baseline.py
            ${CMAKE_SOURCE_DIR}/Scripts/run_render_quality_performance_calibration.ps1
            ${CMAKE_SOURCE_DIR}/Scripts/test_render_quality_qualification.py
        TAGS subsystem.render trait.contract suite.gfx24-qualification
        SUITE gfx24-qualification
        TIMEOUT 60
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    endforeach()

    rvx_add_validation_test(
        LANE unit
        NAME RenderQualityCrossBackendValidationSelfTest
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/Scripts/test_render_quality_cross_backend.py
            -v
        BUILD_TARGETS RenderQualityCrossBackendValidation
        REQUIRED_FILES
            ${CMAKE_SOURCE_DIR}/Scripts/check_render_quality_bundle.py
            ${CMAKE_SOURCE_DIR}/Scripts/check_render_quality_series.py
            ${CMAKE_SOURCE_DIR}/Scripts/compare_render_quality_backends.py
            ${CMAKE_SOURCE_DIR}/Scripts/test_render_quality_cross_backend.py
            ${CMAKE_SOURCE_DIR}/Scripts/test_render_quality_qualification.py
            ${CMAKE_SOURCE_DIR}/Tests/RenderQuality/Policies/cross-backend-visual-policy-v1.json
            ${CMAKE_SOURCE_DIR}/Samples/RenderVerseSamples/Manifests/renderverse-samples.json
        TAGS subsystem.render trait.contract suite.cross-backend
        TIMEOUT 60
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
endif()
