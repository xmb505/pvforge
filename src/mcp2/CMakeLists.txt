cmake_minimum_required(VERSION 3.21)

project(PVForgeMcp2 VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Network)

if(NOT TARGET pvf_model)
    add_subdirectory(../model ${CMAKE_CURRENT_BINARY_DIR}/pvf-model)
endif()

if(NOT TARGET pvf_assets)
    add_subdirectory(../assets ${CMAKE_CURRENT_BINARY_DIR}/pvf-assets)
endif()

if(NOT TARGET pvf_store)
    add_subdirectory(../store ${CMAKE_CURRENT_BINARY_DIR}/pvf-store)
endif()

if(NOT TARGET pvf_anim)
    add_subdirectory(../anim ${CMAKE_CURRENT_BINARY_DIR}/pvf-anim)
endif()

if(NOT TARGET pvf_render2)
    add_subdirectory(../render2 ${CMAKE_CURRENT_BINARY_DIR}/pvf-render2)
endif()

# export.video reuses the editor's export pipeline (export2) instead of a
# second encoder.  Frame providers for video/HTML layers are injected by the
# editor through mcp2/ExportSession.h, so this module keeps no dependency on
# pvf_next_services.
if(NOT TARGET pvf_export2)
    add_subdirectory(../export2 ${CMAKE_CURRENT_BINARY_DIR}/pvf-export2)
endif()

add_library(pvf_mcp2 STATIC
    Service.cpp
    Support.cpp
    ProjectTools.cpp
    EntityContentSupport.cpp
    EntityCreateTools.cpp
    EntityReadTools.cpp
    EntityEditTools.cpp
    EntityTrimTools.cpp
    EntityDeleteTools.cpp
    EntityToolsInternal.h
    KeyframePayload.cpp
    KeyframePayload.h
    KeyframeTools.cpp
    SolverTools.cpp
    PreviewTools.cpp
    AssetTools.cpp
    SchemaTools.cpp
    ExportTools.cpp
    ExportTools.h
    ExportSession.cpp
    ExportSession.h
    HttpServer.h
    HttpServer.cpp
    EndpointFile.h
    EndpointFile.cpp
)

target_include_directories(pvf_mcp2 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(pvf_mcp2 PUBLIC
    pvf_model
    pvf_store
    pvf_assets
    pvf_anim
    pvf_render2
    pvf_export2
    Qt6::Core
    Qt6::Gui
    Qt6::Network
)
target_compile_features(pvf_mcp2 PUBLIC cxx_std_20)

include(CTest)

if(BUILD_TESTING)
    find_package(Qt6 6.5 REQUIRED COMPONENTS Test)

    add_executable(pvf_mcp2_tests
        tests/mcp2_tests.cpp
        tests/mcp2_security_tests.cpp
        tests/mcp2_tests.h
        tests/mcp2_test_fixture.h
    )
    target_link_libraries(pvf_mcp2_tests PRIVATE pvf_mcp2 Qt6::Test)

    set(PVF_MCP2_TEST_CASES
        createTreeOneCommit
        keyframesSetRespectsDuration
        solverDrivenTrackRejectsNormalKeys
        trimSolverRules
        trimSolverCutPose
        moveTrimReparentValidation
        reparentPreserveWorldKeepsPosition
        lockedEntityRejectsWrite
        deleteRequiresConfirm
        assetImportDeduplicates
        assetImportOutsideNeedsConfirm
        markersSetListRemove
        historyUndoRedo
        defaultRowIsHighestPlusOne
        twoCallsTwoCommits
        createManyRollsBack
        keyframesSetManyRollsBack
        assetAssignAndUnassign
        duplicateSubtreeOneCommit
        projectUpdateRejectsFpsAndResolution
        deleteManyMergesHierarchy
        listToolsAndSchema
        solverCreateUpdateDelete
        solverValidationRejects
        viewStateReturnsInjected
        previewRenderFrameWritesPng
        previewRefusesUnapprovedBase64
        previewTempFilesArePruned
        previewRejectsOversize
        solverEvaluateNestedEntity
        moveRowOnlyAndGetDefaults
        entityGetIncludesSolvers
        textualContentCanBecomeEmpty
        wholeFrameKeyframesStrictAndUpsert
        legacySplitTrackRejected
        writeFlagsReflectService
        previewDocumentContract
        previewRateLimit
        assetSourceInClamped
        assetMissingContentStillListed
        deleteReportsSolverDependencies
        reparentPreserveWorldRejectsKeyframes
        assetImportRejectsOversize
        stopBlocksWrites
        stopKeepsReadsWorking
        resumeRestoresWrites
        createManyAbortsMidBatch
    )

    foreach(test_case IN LISTS PVF_MCP2_TEST_CASES)
        add_test(NAME mcp2.${test_case} COMMAND pvf_mcp2_tests ${test_case})
        set_tests_properties(mcp2.${test_case} PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_IM_MODULE=none")
    endforeach()

    # All preview cases share the per-user preview directory; serialise them so
    # the TTL/LRU assertions cannot race with another process pruning the same
    # directory.
    set_tests_properties(
        mcp2.previewRenderFrameWritesPng
        mcp2.previewRefusesUnapprovedBase64
        mcp2.previewTempFilesArePruned
        mcp2.previewRejectsOversize
        mcp2.previewDocumentContract
        mcp2.previewRateLimit
        PROPERTIES RESOURCE_LOCK pvforge_preview_dir)

    # PR1 (#146) regressions live in their own binary/file: the historical
    # mcp2_tests.cpp is under a size ratchet and must not grow for new cases.
    add_executable(pvf_mcp2_pr1_tests tests/mcp2_pr1_tests.cpp)
    target_link_libraries(pvf_mcp2_pr1_tests PRIVATE pvf_mcp2 Qt6::Test)
    set(PVF_MCP2_PR1_TEST_CASES
        pr1UpdateRejectsFlatContent
        pr1KeyframesMissingFieldsListedAtOnce
        pr1EasingNamesAreCaseInsensitive
        pr1PrivateTimelineAllowsNegativeRow
        pr1ReparentToMainTimelineDropsNegativeRow
    )
    foreach(test_case IN LISTS PVF_MCP2_PR1_TEST_CASES)
        add_test(NAME mcp2.${test_case} COMMAND pvf_mcp2_pr1_tests ${test_case})
        set_tests_properties(mcp2.${test_case} PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_IM_MODULE=none")
    endforeach()

    add_executable(pvf_mcp2_http_tests tests/http_server_tests.cpp)
    target_link_libraries(pvf_mcp2_http_tests PRIVATE
        pvf_mcp2
        Qt6::Test
        Qt6::Network
    )

    # PR3 acceptance tests live in their own binary: they exercise the contact
    # sheet, the HTTP image content block and the summary/tree read models.
    add_executable(pvf_mcp2_pr3_tests tests/mcp2_pr3_tests.cpp)
    target_link_libraries(pvf_mcp2_pr3_tests PRIVATE
        pvf_mcp2
        Qt6::Test
        Qt6::Network
    )
    set(PVF_MCP2_PR3_TEST_CASES
        renderRangeFromFrames
        renderRangeFromToCount
        renderRangeRejectsInvalidArguments
        renderRangeCountsAsOnePreviewSlot
        renderRangeBase64Output
        httpImageContentBlock
        summaryTimelineRows
        entityListTreeNesting
        entityListTreeCycleGuard
    )
    foreach(test_case IN LISTS PVF_MCP2_PR3_TEST_CASES)
        add_test(NAME mcp2.${test_case} COMMAND pvf_mcp2_pr3_tests ${test_case})
        set_tests_properties(mcp2.${test_case} PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_IM_MODULE=none")
    endforeach()
    # These cases share the per-user preview directory with the preview tests
    # above; serialise them so LRU/TTL pruning cannot race across processes.
    set_tests_properties(
        mcp2.renderRangeFromFrames
        mcp2.renderRangeFromToCount
        mcp2.renderRangeRejectsInvalidArguments
        mcp2.renderRangeCountsAsOnePreviewSlot
        mcp2.renderRangeBase64Output
        mcp2.httpImageContentBlock
        PROPERTIES RESOURCE_LOCK pvforge_preview_dir)

    # Safety regressions live in their own binary: the historical test file is
    # under a size ratchet and a second process would only duplicate the
    # fixture.
    add_executable(pvf_mcp2_safety_tests tests/mcp2_safety_tests.cpp)
    target_link_libraries(pvf_mcp2_safety_tests PRIVATE pvf_mcp2 Qt6::Test)
    set(PVF_MCP2_SAFETY_TEST_CASES
        historyUndoFlushesPendingHumanEdit
        commitFailureRollsBackCleanly
        timedOutFinishWritesNothing
        assetDeleteTrashesAndUndoRestores
    )
    foreach(test_case IN LISTS PVF_MCP2_SAFETY_TEST_CASES)
        add_test(NAME mcp2.${test_case} COMMAND pvf_mcp2_safety_tests ${test_case})
        set_tests_properties(mcp2.${test_case} PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_IM_MODULE=none")
    endforeach()

    # PR2 self-description contracts (tool descriptions, error catalogue,
    # pitfalls guide, dead project.update argument) live in their own binary so
    # the historical mcp2 test file stays under its size ratchet.
    add_executable(pvf_mcp2_pr2_tests tests/mcp2_pr2_tests.cpp)
    target_link_libraries(pvf_mcp2_pr2_tests PRIVATE pvf_mcp2 Qt6::Test)
    set(PVF_MCP2_PR2_TEST_CASES
        toolsListDocumentsKeyframeAnimationParams
        errorsSchemaListsAllCodes
        guidePitfallsTopicAvailable
        projectUpdateRejectsDeadConfirm
        entityUpdatePatchSchemaListsAllowedKeys
        trimAndMarkersSchemasDocumentDefaults
        assetDeleteReportsUsedByEntities
        guidesPointAtExportTools
    )
    foreach(test_case IN LISTS PVF_MCP2_PR2_TEST_CASES)
        add_test(NAME mcp2.${test_case} COMMAND pvf_mcp2_pr2_tests ${test_case})
        set_tests_properties(mcp2.${test_case} PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_IM_MODULE=none")
    endforeach()

    # export.video/export.status live in their own binary: argument validation
    # plus one real encode, which needs a longer timeout than the other cases.
    add_executable(pvf_mcp2_export_tests tests/mcp2_export_tests.cpp)
    target_link_libraries(pvf_mcp2_export_tests PRIVATE pvf_mcp2 Qt6::Test)
    set(PVF_MCP2_EXPORT_TEST_CASES
        toolsListedAndDocumented
        rejectsRelativePath
        rejectsDisallowedSuffix
        requiresOverwriteForExistingFile
        rejectsRangeOutsideCamera
        rejectsBadCrfAndFps
        statusWithoutJob
        statusReportsLastJobAfterSuccess
        statusReportsTerminalFailure
        exportNotifiesFinishedOnEveryReturn
        concurrentExportIsRefusedBeforeInstallingProviders
        failedEncodeReleasesExportSlot
        successfulExportReleasesInstalledProviders
        realExportWritesMp4
        realExportUsesInjectedFrameProviders
        placeholderFramesAreRefused
        editorSnapshotReplacesProject
    )
    foreach(test_case IN LISTS PVF_MCP2_EXPORT_TEST_CASES)
        add_test(NAME mcp2.${test_case} COMMAND pvf_mcp2_export_tests ${test_case})
        set_tests_properties(mcp2.${test_case} PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_IM_MODULE=none"
            TIMEOUT 120
            SKIP_RETURN_CODE 77)
    endforeach()

    set(PVF_MCP2_HTTP_TEST_CASES
        httpInitialize
        httpToolsList
        httpToolsCallProjectGet
        httpSecurityAndLimits
        httpNotificationsAndErrors
        httpCredentialsRotateAcrossRestart
        httpDefaultConfigUsesFixedPort
        httpPortConflictFailsClearly
        httpRejectsSymlinkedConfig
        httpCleansStaleEndpoint
        httpFailedBindRemovesStaleEndpoint
        httpFailedBindPreservesLiveEndpoint
        httpStopAiBlocksWrites
    )

    foreach(test_case IN LISTS PVF_MCP2_HTTP_TEST_CASES)
        add_test(NAME mcp2.${test_case} COMMAND pvf_mcp2_http_tests ${test_case})
        set_tests_properties(mcp2.${test_case} PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_IM_MODULE=none")
    endforeach()
    # These two bind the real default port (47821). Share the lock with the
    # pvf.* self-tests so parallel CTest runs do not steal it from each other.
    set_tests_properties(
        mcp2.httpDefaultConfigUsesFixedPort
        mcp2.httpPortConflictFailsClearly
        PROPERTIES RESOURCE_LOCK pvforge_mcp_port)
endif()
