cmake_minimum_required(VERSION 3.21)

project(PVForgeWorkbench VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Sql)

include(CTest)

# Standalone builds pull in render2 (and through it model/assets/anim/solver).
# Keep dependency tests disabled; this module only runs its own suite.
if(NOT TARGET pvf_render2)
    set(PVF_WORKBENCH_BUILD_TESTING ${BUILD_TESTING})
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../render2
                     ${CMAKE_CURRENT_BINARY_DIR}/render2_dep)
    set(BUILD_TESTING ${PVF_WORKBENCH_BUILD_TESTING} CACHE BOOL "" FORCE)
endif()

if(NOT TARGET pvf_perf)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../perf
                     ${CMAKE_CURRENT_BINARY_DIR}/perf_dep)
endif()

if(NOT TARGET pvf_framecache)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../framecache
                     ${CMAKE_CURRENT_BINARY_DIR}/framecache_dep)
endif()

add_library(pvf_workbench STATIC
    Cache.cpp
    MetaBuilder.cpp
    Qoi.cpp
)

target_include_directories(pvf_workbench PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

target_link_libraries(pvf_workbench
    PUBLIC pvf_render2 Qt6::Core Qt6::Gui Qt6::Sql pvf_perf pvf_framecache
)

target_compile_features(pvf_workbench PUBLIC cxx_std_20)

if(BUILD_TESTING)
    find_package(Qt6 6.5 REQUIRED COMPONENTS Test)

    add_executable(pvf_workbench_tests tests/WorkbenchCacheTests.cpp)
    target_link_libraries(pvf_workbench_tests PRIVATE pvf_workbench Qt6::Test)

    set(PVF_WORKBENCH_TEST_CASES
        metaIsStable
        metaTracksActiveEntity
        metaIgnoresInactiveEntity
        metaTracksVisibilityAndContent
        metaTracksMissingAsset
        metaTracksCameraBackgroundAndTarget
        metaTracksHtmlVariables
        metaTracksHtmlTimeline
        metaTracksContentFields
        metaTracksContentTracks
        signatureAndSize
        renderRectAndExpandedSize
        metaTracksExpandAndTransparency
        signatureTracksExpandAndTransparency
        metaMarksRasterAssets
        qoiRoundtrip
        qoiRejectsInvalid
    )

    foreach(test_case IN LISTS PVF_WORKBENCH_TEST_CASES)
        add_test(NAME workbench.${test_case}
                 COMMAND pvf_workbench_tests ${test_case})
        set_tests_properties(workbench.${test_case} PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_IM_MODULE=none"
            TIMEOUT 120
        )
    endforeach()

    add_executable(pvf_workbench_cache_store_tests
                   tests/WorkbenchCacheStoreTests.cpp)
    target_link_libraries(pvf_workbench_cache_store_tests
                          PRIVATE pvf_workbench Qt6::Test)

    set(PVF_WORKBENCH_CACHE_STORE_TEST_CASES
        cacheStoreLookup
        cacheEncodeStoreEncoded
        cacheEncodesWebpOnWorkerThread
        cacheEncodesWebpConcurrently
        cacheMetaMismatch
        cacheSurvivesRestart
        cacheDiskLru
        cacheMemoryBudget
        cacheClear
        cacheCleansOrphanFrames
        cacheStoresRasterAsWebp
        cacheMigratesLegacyIndexWithoutFalseHits
        cacheSwitchesCodecWhenRasterChanges
        cachePerCameraDirectories
        cacheUsageMatchesStats
        audioOnlyFramesShareOneRecord
        audioAncestorKeepsTransformWithoutPlaybackState
        staticEntityReusesFrameZero
        dynamicMediaDoesNotReuseFrameZero
        editAndUndoInvalidateThenHit
        emptyAndNonVisualFramesShareOneMeta
    )

    foreach(test_case IN LISTS PVF_WORKBENCH_CACHE_STORE_TEST_CASES)
        add_test(NAME workbench.${test_case}
                 COMMAND pvf_workbench_cache_store_tests ${test_case})
        set_tests_properties(workbench.${test_case} PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_IM_MODULE=none"
            TIMEOUT 120
        )
    endforeach()

    # Decode-side guarantees: the painted pixel format of a hit, the deferred
    # last-access writes and the memory-LRU-before-disk order.
    add_executable(pvf_workbench_cache_decode_tests
                   tests/WorkbenchCacheDecodeTests.cpp)
    target_link_libraries(pvf_workbench_cache_decode_tests
                          PRIVATE pvf_workbench Qt6::Test)

    set(PVF_WORKBENCH_CACHE_DECODE_TEST_CASES
        qoiHitIsPremultiplied
        webpHitIsPremultiplied
        hitsDeferLastAccessWrites
        memoryHitDoesNotReadDisk
    )

    foreach(test_case IN LISTS PVF_WORKBENCH_CACHE_DECODE_TEST_CASES)
        add_test(NAME workbench.${test_case}
                 COMMAND pvf_workbench_cache_decode_tests ${test_case})
        set_tests_properties(workbench.${test_case} PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_IM_MODULE=none"
            TIMEOUT 120
        )
    endforeach()

    # Manual benchmark, not a CTest case: prints the decode cost table the
    # "keep lookup() synchronous" decision rests on.  See tests/DecodeBench.cpp.
    add_executable(pvf_workbench_decode_bench tests/DecodeBench.cpp)
    target_link_libraries(pvf_workbench_decode_bench
                          PRIVATE pvf_workbench Qt6::Gui)
endif()
