#!/usr/bin/env bash
# MSYS2（MINGW64）依赖安装脚本，Windows CI 与本地共用。
#
#   ci/install-deps-msys2.sh
#
# 必须在 MSYS2 的 MINGW64 终端里运行（不是 cmd/PowerShell，也不是 MSYS
# 环境）。Linux 用 ci/install-deps.sh，两者互不替代。
#
# 需要：Qt 6.5+（qt6-base/qt6-multimedia/qt6-tools）、FFmpeg 开发包、
# Ninja、pkgconf、GCC。MSVC + vcpkg 不走这个脚本，见 README 的说明。
set -euo pipefail

if [ -z "${MSYSTEM:-}" ]; then
    echo "错误：请在 MSYS2 的 MINGW64 终端中运行本脚本（当前不是 MSYS2）。" >&2
    exit 2
fi
if [ "$MSYSTEM" != "MINGW64" ]; then
    echo "错误：只支持 MINGW64，当前 MSYSTEM=$MSYSTEM。" >&2
    exit 2
fi

pacman -S --needed --noconfirm \
    mingw-w64-x86_64-gcc \
    mingw-w64-x86_64-cmake \
    mingw-w64-x86_64-ninja \
    mingw-w64-x86_64-pkgconf \
    mingw-w64-x86_64-qt6-base \
    mingw-w64-x86_64-qt6-multimedia \
    mingw-w64-x86_64-qt6-tools \
    mingw-w64-x86_64-ffmpeg

echo "依赖安装完成。接下来："
echo "  cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF"
echo "  cmake --build build -j"
echo "  ./build/pvforge.exe"
