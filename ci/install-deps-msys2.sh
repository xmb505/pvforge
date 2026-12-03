#!/usr/bin/env bash
# MSYS2 依赖安装脚本，Windows CI 与本地共用。
#
#   ci/install-deps-msys2.sh
#
# 在 MSYS2 的 UCRT64 终端里运行（CI 用的就是 UCRT64：当前 MSYS2 的
# qt6-multimedia 只发布在 UCRT64 仓库，MINGW64 仓库里没有）。
# 在 MINGW64 终端里也允许运行，但依赖可能装不齐。
# Linux 用 ci/install-deps.sh，两者互不替代。
#
# 需要：Qt 6.5+（qt6-base/qt6-multimedia/qt6-tools）、FFmpeg 开发包、
# Ninja、pkgconf、GCC。MSVC + vcpkg 不走这个脚本，见 README 的说明。
set -euo pipefail

if [ -z "${MSYSTEM:-}" ]; then
    echo "错误：请在 MSYS2 的 UCRT64 终端中运行本脚本（当前不是 MSYS2）。" >&2
    exit 2
fi
case "$MSYSTEM" in
    UCRT64)  PREFIX=mingw-w64-ucrt-x86_64 ;;
    MINGW64) PREFIX=mingw-w64-x86_64 ;;
    *)
        echo "错误：只支持 UCRT64 / MINGW64，当前 MSYSTEM=$MSYSTEM。" >&2
        exit 2
        ;;
esac

# Refresh the database: the setup-msys2 image can ship an older snapshot than
# the mirror, and installing by name then fails with "target not found".
pacman -Sy --noconfirm
pacman -S --needed --noconfirm \
    "${PREFIX}-gcc" \
    "${PREFIX}-cmake" \
    "${PREFIX}-ninja" \
    "${PREFIX}-pkgconf" \
    "${PREFIX}-qt6-base" \
    "${PREFIX}-qt6-multimedia" \
    "${PREFIX}-qt6-tools" \
    "${PREFIX}-ffmpeg"

echo "依赖安装完成。接下来："
echo "  cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF"
echo "  cmake --build build -j"
echo "  ./build/pvforge.exe"
