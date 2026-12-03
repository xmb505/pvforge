cmake_minimum_required(VERSION 3.21)

project(PVForgeVideo2 VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Test)
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../cmake")
include(PvfFfmpeg)
pvf_require_ffmpeg()

# Standalone build: pull in the sibling asset module unless a parent build
# already provides it.
if(NOT TARGET pvf_assets)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../assets
                     ${CMAKE_CURRENT_BINARY_DIR}/assets_dep)
endif()

add_library(pvf_video2 STATIC
    VideoFrames.h
    VideoFrames.cpp
    VideoSequenceService.h
    VideoSequenceService.cpp
    VideoExtractionQueue.h
    VideoExtractionQueue.cpp
)

target_include_directories(pvf_video2 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

target_link_libraries(pvf_video2
    PUBLIC
    pvf_assets
    Qt6::Core
    Qt6::Gui
    PRIVATE
    Pvf::FFmpeg
)

target_compile_features(pvf_video2 PUBLIC cxx_std_20)

include(CTest)

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
