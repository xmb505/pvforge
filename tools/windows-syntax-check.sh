#!/usr/bin/env bash
# windows-syntax-check.sh - cross-target (-fsyntax-only) check for the Windows port.
#
# What it does
#   Compiles every src/**/*.cpp (including the per-module tests/ directories)
#   as C++20 for x86_64-windows-gnu with -fsyntax-only. No object files, no
#   linking, no moc. It catches Windows-target compile breakage (missing
#   headers, Win32 API signature drift, Q_OS_WIN branches that never build
#   on Linux).
#
# What it is NOT
#   - Not a build: it does not link and never runs the binaries.
#   - Not the CI gate. The real gate is MSYS2 MinGW-w64 + Qt 6.10/6.11 +
#     FFmpeg 9; this tool is the cheap local pre-flight for that gate.
#   - Not a substitute for a Windows smoke test.
#
# Limits
#   MinGW-w64 ships unistd.h, getpid(), pipe() and kill(), so POSIX includes
#   that would break on MSVC still pass here (that is correct for the MSYS2
#   CI target). Runtime paths such as /proc/... and POSIX process semantics
#   are only strings/decls to the compiler: this check will NOT catch them.
#   Review those in the Q_OS_WIN branches by hand.
#
# Toolchain route
#   Zig (pip wheel, pinned below) ships its own clang + mingw-w64 headers +
#   libc++. The script uses `zig clang` directly with -fsyntax-only. Plain
#   `zig c++ -fsyntax-only` is NOT used: zig 0.17.1 appends `-c -o` and then
#   fails to rename the object out of its temp dir. `zig clang` with the
#   exact flags zig would pass (see build_flags) avoids that path.
#
#   Qt module macros (QT_CORE_LIB, QT_GUI_LIB, QT_WIDGETS_LIB, ...) are part
#   of Qt's own INTERFACE_COMPILE_DEFINITIONS. Without them Qt headers hide
#   whole APIs (e.g. QTest::mousePress under QT_WIDGETS_LIB), so they are
#   passed here too.
#
#   Test .cpp files that end in `#include "X.moc"` need automoc output. The
#   host Qt's moc (6.10+ is fine, output is compiler-independent) is located
#   via $PVFORGE_MOC, then `moc` on PATH, then /usr/lib/qt6/libexec/moc.
#   Each source gets its own moc output directory under $CACHE_DIR/work, so
#   equal basenames in different test folders cannot collide. Per-file
#   compiler logs stay there too and are kept only when something failed.
#
# Dependencies (downloaded once, never touched by `check`)
#   $PVFORGE_WINCHECK_CACHE (default: <repo>/.cache/pvforge-wincheck)
#   ├── zigpkg/ziglang/                 zig 0.17.1 (+ bundled clang/libc/mingw)
#   ├── deps/qt6-base/mingw64/include   Qt 6.11.2 base headers
#   ├── deps/qt6-multimedia/.../include Qt 6.11.2 multimedia headers
#   └── deps/ffmpeg/mingw64/include     FFmpeg 9.1 headers
#   Plus a host Qt moc for the ~28 tests that `#include "*.moc"`; install
#   qt6-base-dev-tools or set PVFORGE_MOC=/path/to/moc.
#   The repo-local .cache/ is git-ignored, so nothing here enters the tree.
#   $HOME is read-only in this sandbox and /tmp is per-invocation, hence the
#   default. Override with PVFORGE_WINCHECK_CACHE=/some/writable/dir.
#
# Usage
#   tools/windows-syntax-check.sh            # check everything (default)
#   tools/windows-syntax-check.sh fetch      # (re)download the deps, then check
#   tools/windows-syntax-check.sh -j 8       # parallel jobs (default: nproc)
#   tools/windows-syntax-check.sh --only mcp2        # substring filter on path
#   tools/windows-syntax-check.sh --first 3          # errors printed per file
#   tools/windows-syntax-check.sh -v                 # keep compiler warnings
#   tools/windows-syntax-check.sh -h
#
# Exit codes
#   0  every file passed
#   1  at least one file failed
#   2  toolchain/deps missing or usage error (message says how to fetch)
#
# Runtime network
#   `check` never touches the network. `fetch` downloads ~45 MB of MSYS2
#   packages plus the ~100 MB ziglang wheel from the mirrors pinned below.
#   If a mirror rotates a version away, bump the *_VER variables here.

set -uo pipefail

REPO_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
CACHE_DIR=${PVFORGE_WINCHECK_CACHE:-$REPO_ROOT/.cache/pvforge-wincheck}

# --- pinned versions -------------------------------------------------------
ZIG_VERSION=0.17.1                          # pip package ziglang==$ZIG_VERSION
QT_VERSION=6.11.2                           # qt6-base / qt6-multimedia pair
QT_BASE_BUILD=2                             # package release number
QT_MM_BUILD=1
FFMPEG_VERSION=9.1-2                        # package release number included
MSYS2_MIRROR=${PVFORGE_MSYS2_MIRROR:-https://mirrors.tuna.tsinghua.edu.cn/msys2/mingw/mingw64}
PYPI_MIRROR=${PVFORGE_PYPI_MIRROR:-https://pypi.tuna.tsinghua.edu.cn/simple}

QT_BASE_PKG=mingw-w64-x86_64-qt6-base-${QT_VERSION}-${QT_BASE_BUILD}-any.pkg.tar.zst
QT_MM_PKG=mingw-w64-x86_64-qt6-multimedia-${QT_VERSION}-${QT_MM_BUILD}-any.pkg.tar.zst
FFMPEG_PKG=mingw-w64-x86_64-ffmpeg-${FFMPEG_VERSION}-any.pkg.tar.zst

ZIG_EXE=$CACHE_DIR/zigpkg/ziglang/zig
QT_BASE=$CACHE_DIR/deps/qt6-base/mingw64/include/qt6
QT_MM=$CACHE_DIR/deps/qt6-multimedia/mingw64/include/qt6
FF_INC=$CACHE_DIR/deps/ffmpeg/mingw64/include

PROJECT_VERSION=0.4.0
BUILD_TYPE=Debug
FIRST_ERRORS=${PVFORGE_FIRST_ERRORS:-5}
JOBS=${PVFORGE_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}
ONLY_FILTER=
SHOW_WARNINGS=0
DO_FETCH=0

find_moc() {
    if [ -n "${PVFORGE_MOC:-}" ]; then
        echo "$PVFORGE_MOC"
    elif command -v moc >/dev/null 2>&1; then
        command -v moc
    elif [ -x /usr/lib/qt6/libexec/moc ]; then
        echo /usr/lib/qt6/libexec/moc
    elif [ -x /usr/lib/qt6/bin/moc ]; then
        echo /usr/lib/qt6/bin/moc
    fi
}
MOC=$(find_moc)

usage() {
    sed -n '2,/^set -uo pipefail/p' "${BASH_SOURCE[0]}" | sed '$d' | sed 's/^# \{0,1\}//'
}

die() { printf 'windows-syntax-check: %s\n' "$*" >&2; exit 2; }

# --- dependency fetch ------------------------------------------------------

fetch_deps() {
    local pkg
    command -v pip3 >/dev/null || die "pip3 not found; install python3-pip"
    command -v curl >/dev/null || die "curl not found"
    command -v tar  >/dev/null || die "tar not found"
    tar --help 2>/dev/null | grep -q -- --zstd || command -v zstd >/dev/null \
        || die "tar without --zstd and no zstd binary; install zstd"

    mkdir -p "$CACHE_DIR/dl" "$CACHE_DIR/deps" "$CACHE_DIR/zigpkg" || \
        die "cannot write $CACHE_DIR (set PVFORGE_WINCHECK_CACHE)"
    [ -w "$CACHE_DIR" ] || die "$CACHE_DIR is not writable (set PVFORGE_WINCHECK_CACHE)"

    echo "== ziglang $ZIG_VERSION -> $CACHE_DIR/zigpkg"
    PIP_NO_CACHE_DIR=1 pip3 install --disable-pip-version-check --no-input \
        -i "$PYPI_MIRROR" --target "$CACHE_DIR/zigpkg" \
        --upgrade "ziglang==$ZIG_VERSION" || die "pip install ziglang failed"

    echo "== MSYS2 packages <- $MSYS2_MIRROR"
    for pkg in "$QT_BASE_PKG" "$QT_MM_PKG" "$FFMPEG_PKG"; do
        if [ ! -s "$CACHE_DIR/dl/$pkg" ]; then
            echo "   fetching $pkg"
            curl -fSL --retry 3 -m 600 -o "$CACHE_DIR/dl/$pkg.tmp" \
                "$MSYS2_MIRROR/$pkg" || die "download failed: $MSYS2_MIRROR/$pkg"
            mv "$CACHE_DIR/dl/$pkg.tmp" "$CACHE_DIR/dl/$pkg"
        else
            echo "   cached  $pkg"
        fi
    done

    rm -rf "$CACHE_DIR/deps/qt6-base" "$CACHE_DIR/deps/qt6-multimedia" "$CACHE_DIR/deps/ffmpeg"
    for pkg in "$QT_BASE_PKG" "$QT_MM_PKG" "$FFMPEG_PKG"; do
        local dest
        case "$pkg" in
            *qt6-base*)       dest=$CACHE_DIR/deps/qt6-base ;;
            *qt6-multimedia*) dest=$CACHE_DIR/deps/qt6-multimedia ;;
            *)                dest=$CACHE_DIR/deps/ffmpeg ;;
        esac
        mkdir -p "$dest"
        echo "   extracting $pkg"
        tar --zstd -xf "$CACHE_DIR/dl/$pkg" -C "$dest" || die "extract failed: $pkg"
    done

    check_deps || die "fetch finished but deps are still incomplete"
    echo "== deps ready: $CACHE_DIR"
}

check_deps() {
    local missing=1
    if [ ! -x "$ZIG_EXE" ]; then
        echo "missing: zig $ZIG_VERSION ($ZIG_EXE)" >&2
        missing=0
    fi
    if [ ! -d "$QT_BASE/QtCore" ]; then
        echo "missing: Qt $QT_VERSION base headers ($QT_BASE)" >&2
        missing=0
    fi
    if [ ! -d "$QT_MM/QtMultimedia" ]; then
        echo "missing: Qt $QT_VERSION multimedia headers ($QT_MM)" >&2
        missing=0
    fi
    if [ ! -f "$FF_INC/libavformat/avformat.h" ]; then
        echo "missing: FFmpeg $FFMPEG_VERSION headers ($FF_INC)" >&2
        missing=0
    fi
    [ "$missing" = 1 ]
}

# --- compiler invocation ---------------------------------------------------
# Mirrors the flags `zig c++` passes for x86_64-windows-gnu (captured with
# ZIG_VERBOSE_CC=1), minus codegen. Keep in sync with zig upgrades.

LIB=$CACHE_DIR/zigpkg/ziglang/lib

build_flags() {
    # Module macros Qt's CMake exports as INTERFACE_COMPILE_DEFINITIONS.
    QDEFS=(
        -DQT_CORE_LIB -DQT_GUI_LIB -DQT_WIDGETS_LIB -DQT_NETWORK_LIB
        -DQT_CONCURRENT_LIB -DQT_MULTIMEDIA_LIB -DQT_SQL_LIB -DQT_TESTLIB_LIB
    )

    # Qt ships every module's headers in its own top-level directory; add the
    # ones that are present instead of hard-coding a list that drifts.
    QINCS=(-I"$QT_BASE")
    local d
    for d in "$QT_BASE"/*/; do
        [ -d "$d" ] && QINCS+=(-I"${d%/}")
    done
    QINCS+=(-I"$QT_MM" -I"$QT_MM/QtMultimedia" -I"$QT_MM/QtMultimediaWidgets")
    QINCS+=(-I"$FF_INC" -I"$REPO_ROOT/src")

    CFLAGS=(
        -target x86_64-unknown-windows-gnu
        -std=c++20
        -fsyntax-only
        -fno-spell-checking
        -nostdinc -nostdinc++
        -D__MSVCRT_VERSION__=0xE00
        -D_WIN32_WINNT=0x0a00
        -D__CRT__NO_INLINE
        -D_LIBCPP_ABI_VERSION=1
        -D_LIBCPP_ABI_NAMESPACE=__1
        -D_LIBCPP_HAS_THREADS=1
        -D_LIBCPP_HAS_MONOTONIC_CLOCK
        -D_LIBCPP_HAS_TERMINAL
        -D_LIBCPP_HAS_MUSL_LIBC=0
        -D_LIBCXXABI_DISABLE_VISIBILITY_ANNOTATIONS
        -D_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS
        -D_LIBCPP_HAS_VENDOR_AVAILABILITY_ANNOTATIONS=0
        -D_LIBCPP_HAS_FILESYSTEM=1
        -D_LIBCPP_HAS_RANDOM_DEVICE
        -D_LIBCPP_HAS_LOCALIZATION
        -D_LIBCPP_HAS_UNICODE
        -D_LIBCPP_HAS_WIDE_CHARACTERS
        -D_LIBCPP_HAS_NO_STD_MODULES
        -D_LIBCPP_PSTL_BACKEND_SERIAL
        -D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_NONE
        -D_LIBCPP_ASSERTION_SEMANTIC_DEFAULT=_LIBCPP_ASSERTION_SEMANTIC_IGNORE
        -isystem "$LIB/libcxx/include"
        -isystem "$LIB/libcxxabi/include"
        -isystem "$LIB/include"
        -isystem "$LIB/libc/include/x86_64-windows-gnu"
        -isystem "$LIB/libc/include/generic-mingw"
        -isystem "$LIB/libc/include/x86_64-windows-any"
        -isystem "$LIB/libc/include/any-windows-any"
        -isystem "$LIB/libunwind/include"
        -DUNICODE -D_UNICODE
        -DNOMINMAX -DWIN32_LEAN_AND_MEAN -D_USE_MATH_DEFINES
        "-DPVFORGE_VERSION=\"$PROJECT_VERSION\""
        "-DPVFORGE_BUILD_TYPE=\"$BUILD_TYPE\""
        -DPVFORGE_TEST_HOOKS
        "${QDEFS[@]}"
        "${QINCS[@]}"
    )
    # Warnings are noise for a port baseline; -v restores them.
    [ "$SHOW_WARNINGS" = 1 ] || CFLAGS+=(-w)

    # moc only understands -I/-D. Reuse the same project/Qt/FFmpeg view.
    MOCFLAGS=("${QDEFS[@]}" -DUNICODE -D_UNICODE "-DPVFORGE_VERSION=\"$PROJECT_VERSION\""
              "-DPVFORGE_BUILD_TYPE=\"$BUILD_TYPE\"" -DPVFORGE_TEST_HOOKS
              "${QINCS[@]}")
}

# Compile one file; writes compiler output to $2, returns compiler status.
# $3, if given, is an extra include dir holding this file's generated moc.
compile_one() {
    local rel=$1 log=$2 mocdir=${3:-}
    local extra=()
    [ -n "$mocdir" ] && extra=(-iquote "$mocdir")
    ( cd "$REPO_ROOT" && \
      ZIG_GLOBAL_CACHE_DIR="$CACHE_DIR/zig-global" \
      ZIG_LOCAL_CACHE_DIR="$CACHE_DIR/zig-local" \
      "$ZIG_EXE" clang "${CFLAGS[@]}" "${extra[@]}" "$rel" ) >"$log" 2>&1
}

# Generate the automoc include a test .cpp asks for. Echoes the .moc path on
# success, nothing on failure (log in $2).
gen_moc() {
    local rel=$1 log=$2 name out dir
    name=$(sed -n 's/^[[:space:]]*#include[[:space:]]*"\([^"]*\.moc\)".*/\1/p' "$rel" | head -n1)
    [ -n "$name" ] || return 1
    dir=$WORK/moc/$3
    mkdir -p "$dir"
    out=$dir/$name
    ( cd "$REPO_ROOT" && "$MOC" "${MOCFLAGS[@]}" "$rel" -o "$out" ) >"$log" 2>&1 || return 1
    [ -f "$out" ] || return 1
    echo "$out"
}

print_errors() {
    local log=$1 n=${2:-$FIRST_ERRORS}
    grep -E 'error:' "$log" | head -n "$n" | sed 's/^/    /'
    local total
    total=$(grep -cE 'error:' "$log")
    if [ "$total" -gt "$n" ]; then
        echo "    ... ($((total - n)) more error lines; full log: $log)"
    fi
    [ -s "$log" ] && ! grep -qE 'error:' "$log" && sed -n '1,5p' "$log" | sed 's/^/    /'
}

# --- main ------------------------------------------------------------------

while [ $# -gt 0 ]; do
    case "$1" in
        fetch|--fetch)   DO_FETCH=1 ;;
        -j|--jobs)       JOBS=${2:-}; shift ;;
        --only)          ONLY_FILTER=${2:-}; shift ;;
        --first)         FIRST_ERRORS=${2:-}; shift ;;
        -v|--warnings)   SHOW_WARNINGS=1 ;;
        -h|--help)       usage; exit 0 ;;
        -*)              usage >&2; die "unknown option: $1" ;;
        *)               usage >&2; die "unknown argument: $1" ;;
    esac
    shift
done

[ "$DO_FETCH" = 1 ] && fetch_deps
check_deps || die "dependencies missing; run: $0 fetch  (cache: $CACHE_DIR)"
[ -x "$ZIG_EXE" ] || die "zig not executable: $ZIG_EXE"
"$ZIG_EXE" version >/dev/null 2>&1 || die "zig is broken: $ZIG_EXE"
"$ZIG_EXE" clang --version >/dev/null 2>&1 || die "zig clang unavailable in $ZIG_EXE"

[[ "$JOBS" =~ ^[1-9][0-9]*$ ]] || die "bad job count: $JOBS"
[[ "$FIRST_ERRORS" =~ ^[1-9][0-9]*$ ]] || die "bad --first value: $FIRST_ERRORS"

mapfile -t FILES < <(cd "$REPO_ROOT" && find src -name '*.cpp' -print | sort)
[ ${#FILES[@]} -gt 0 ] || die "no src/**/*.cpp files found"
if [ -n "$ONLY_FILTER" ]; then
    mapfile -t FILES < <(printf '%s\n' "${FILES[@]}" | grep -E -- "$ONLY_FILTER")
    [ ${#FILES[@]} -gt 0 ] || die "--only '$ONLY_FILTER' matched no files"
fi

build_flags

MOC_NEEDED=0
for rel in "${FILES[@]}"; do
    if grep -qE '^[[:space:]]*#include[[:space:]]*"[^"]*\.moc"' "$REPO_ROOT/$rel"; then
        MOC_NEEDED=$((MOC_NEEDED + 1))
    fi
done
if [ "$MOC_NEEDED" -gt 0 ]; then
    [ -n "$MOC" ] && [ -x "$MOC" ] || die \
        "$MOC_NEEDED sources include a .moc file but no host moc was found.
  install qt6-base-dev-tools, or set PVFORGE_MOC=/path/to/moc"
    "$MOC" --version >/dev/null 2>&1 || die "moc is not runnable: $MOC"
fi

WORK=$(mkdir -p "$CACHE_DIR/work" && mktemp -d "$CACHE_DIR/work/run.XXXXXX") \
    || die "cannot create work dir under $CACHE_DIR"
mkdir -p "$WORK/log"
KEEP_WORK=0
trap '[ "$KEEP_WORK" = 1 ] || rm -rf "$WORK"' EXIT
START=$(date +%s)

echo "== windows syntax check: ${#FILES[@]} files, $JOBS jobs"
echo "   zig $("$ZIG_EXE" version), clang $( { "$ZIG_EXE" clang --version 2>/dev/null || true; } | head -1 | awk '{print $3}')"
echo "   Qt $QT_VERSION, FFmpeg $FFMPEG_VERSION, cache $CACHE_DIR"
[ "$MOC_NEEDED" -gt 0 ] && echo "   moc: $MOC ($("$MOC" --version 2>/dev/null | tail -1)) for $MOC_NEEDED tests"

running=0
for i in "${!FILES[@]}"; do
    rel=${FILES[$i]}
    (
        mocdir=
        if grep -qE '^[[:space:]]*#include[[:space:]]*"[^"]*\.moc"' "$REPO_ROOT/$rel"; then
            out=$(gen_moc "$rel" "$WORK/log/$i.moc" "$i")
            if [ -n "$out" ]; then
                mocdir=$(dirname "$out")
            else
                { echo "moc failed for $rel:"; cat "$WORK/log/$i.moc"; } >"$WORK/log/$i"
                exit 1
            fi
        fi
        if compile_one "$rel" "$WORK/log/$i" "$mocdir"; then
            : >"$WORK/log/$i.ok"
        fi
    ) &
    running=$((running + 1))
    if [ "$running" -ge "$JOBS" ]; then
        wait -n
        running=$((running - 1))
    fi
done
wait

failed=0
for i in "${!FILES[@]}"; do
    rel=${FILES[$i]}
    if [ -f "$WORK/log/$i.ok" ]; then
        printf '[%3d/%3d] PASS %s\n' "$((i + 1))" "${#FILES[@]}" "$rel"
    else
        failed=$((failed + 1))
        printf '[%3d/%3d] FAIL %s\n' "$((i + 1))" "${#FILES[@]}" "$rel"
        print_errors "$WORK/log/$i"
    fi
done

ELAPSED=$(( $(date +%s) - START ))
echo
echo "=== $(( ${#FILES[@]} - failed )) passed, $failed failed, ${#FILES[@]} total (${ELAPSED}s, $JOBS jobs) ==="
if [ "$failed" -gt 0 ]; then
    KEEP_WORK=1
    echo "failed files:"
    for i in "${!FILES[@]}"; do
        [ -f "$WORK/log/$i.ok" ] || echo "  ${FILES[$i]}"
    done
    echo
    echo "per-file logs kept in: $WORK/log"
    echo "hint: rerun one file with --only <path>, keep all errors with --first 50 -v"
    exit 1
fi
exit 0
