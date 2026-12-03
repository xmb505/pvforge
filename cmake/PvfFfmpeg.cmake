# Portable FFmpeg discovery for the root build and for the standalone module
# builds (each module has its own project(), so it cannot rely on the root
# CMakeLists having defined anything).
#
# Defines the interface imported target `Pvf::FFmpeg`. Resolution order:
#   1. an existing `Pvf::FFmpeg` target (idempotent calls);
#   2. an existing `PkgConfig::FFMPEG` target (old callers);
#   3. pkg-config (Linux, MSYS2, Homebrew, ...);
#   4. find_path/find_library fallback for toolchains without pkg-config
#      (MSVC + vcpkg, or a hand-built FFmpeg prefix). FFMPEG_ROOT and the
#      usual vcpkg variables are honoured as hints.
#
# Keep the target an INTERFACE IMPORTED object instead of an alias: imported
# aliases are scoped to the directory that created them, and the modules are
# configured from their own subdirectories.

function(pvf_require_ffmpeg)
    if(TARGET Pvf::FFmpeg)
        return()
    endif()

    if(TARGET PkgConfig::FFMPEG)
        add_library(Pvf::FFmpeg INTERFACE IMPORTED)
        set_target_properties(Pvf::FFmpeg PROPERTIES
            INTERFACE_LINK_LIBRARIES PkgConfig::FFMPEG)
        return()
    endif()

    set(_pvf_ffmpeg_include_dirs)
    set(_pvf_ffmpeg_link_libraries)

    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(PVF_FFMPEG QUIET IMPORTED_TARGET
            libavformat libavcodec libavutil libswscale libswresample)
        if(TARGET PkgConfig::PVF_FFMPEG)
            message(STATUS "FFmpeg: found through pkg-config")
            add_library(Pvf::FFmpeg INTERFACE IMPORTED)
            set_target_properties(Pvf::FFmpeg PROPERTIES
                INTERFACE_LINK_LIBRARIES PkgConfig::PVF_FFMPEG)
            return()
        endif()
    endif()

    # On Unix-like systems pkg-config was a hard requirement before the Windows
    # port, and the .pc files carry the transitive link flags (Libs.private)
    # that a raw find_library() loses. Keep that guarantee unless the caller
    # explicitly points at a prefix; otherwise a missing development package
    # would fail later as an undefined reference instead of at configure time.
    if(NOT WIN32 AND NOT FFMPEG_ROOT AND NOT DEFINED ENV{FFMPEG_ROOT})
        message(FATAL_ERROR
            "FFmpeg was not found through pkg-config. Install its development "
            "files (Debian/Ubuntu: libavformat-dev libavcodec-dev libavutil-dev "
            "libswscale-dev libswresample-dev; macOS: brew install ffmpeg) or "
            "pass -DFFMPEG_ROOT=/path/to/prefix to use the header/library "
            "fallback.")
    endif()

    # Fallback for toolchains without pkg-config. The hints cover a manual
    # -DFFMPEG_ROOT=..., an environment prefix, and a vcpkg installation used
    # either through the toolchain file or directly.
    set(_pvf_ffmpeg_hints)
    foreach(_hint IN ITEMS
            "${FFMPEG_ROOT}"
            "$ENV{FFMPEG_ROOT}"
            "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}"
            "$ENV{VCPKG_ROOT}/installed/$ENV{VCPKG_DEFAULT_TRIPLET}")
        if(_hint)
            list(APPEND _pvf_ffmpeg_hints "${_hint}")
        endif()
    endforeach()

    find_path(PVF_FFMPEG_INCLUDE_DIR
        NAMES libavformat/avformat.h
        HINTS ${_pvf_ffmpeg_hints}
        PATH_SUFFIXES include)
    if(PVF_FFMPEG_INCLUDE_DIR)
        list(APPEND _pvf_ffmpeg_include_dirs "${PVF_FFMPEG_INCLUDE_DIR}")
    endif()

    foreach(_component avformat avcodec avutil swscale swresample)
        string(TOUPPER "${_component}" _component_upper)
        find_library(PVF_FFMPEG_${_component_upper}_LIBRARY
            NAMES ${_component} lib${_component}
            HINTS ${_pvf_ffmpeg_hints}
            PATH_SUFFIXES lib lib64)
        if(PVF_FFMPEG_${_component_upper}_LIBRARY)
            list(APPEND _pvf_ffmpeg_link_libraries
                 "${PVF_FFMPEG_${_component_upper}_LIBRARY}")
        else()
            message(FATAL_ERROR
                "FFmpeg discovery failed: ${_component} was not found.\n"
                "Install the FFmpeg development files (Debian/Ubuntu: "
                "libavformat-dev libavcodec-dev libavutil-dev libswscale-dev "
                "libswresample-dev; MSYS2: mingw-w64-x86_64-ffmpeg; macOS: "
                "brew install ffmpeg) or point -DFFMPEG_ROOT at a prefix that "
                "contains include/libavformat/avformat.h and the libraries.")
        endif()
    endforeach()

    if(NOT _pvf_ffmpeg_include_dirs)
        message(FATAL_ERROR
            "FFmpeg headers were not found (libavformat/avformat.h). "
            "Install the FFmpeg development files or set FFMPEG_ROOT.")
    endif()

    message(STATUS "FFmpeg: found without pkg-config at "
                   "${_pvf_ffmpeg_include_dirs}")
    add_library(Pvf::FFmpeg INTERFACE IMPORTED)
    set_target_properties(Pvf::FFmpeg PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${_pvf_ffmpeg_include_dirs}"
        INTERFACE_LINK_LIBRARIES "${_pvf_ffmpeg_link_libraries}")
endfunction()
