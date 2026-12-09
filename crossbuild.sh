#!/bin/sh

set -eux

jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null)
[ -n "$jobs" ] || jobs=2

build() {
    echo "building $1"
    name="$1"
    build_dir="build/$name"
    ext="$2"
    shift 2
    rm -rf "$build_dir"
    cmake -DCMAKE_BUILD_TYPE=Release "$@" -B "$build_dir"
    cmake --build "$build_dir" --parallel "$jobs"
    mkdir -p "dist/$name"
    cp "$build_dir/libvlcrm_plugin.$ext" "dist/$name"
}

if [ "$(uname)" = Darwin ]; then
    build macos dylib
else
    build linux so
fi
build win32 dll --toolchain ./toolchains/mingw-w64.cmake -DCMAKE_SYSTEM_PROCESSOR=i686
build win64 dll --toolchain ./toolchains/mingw-w64.cmake
