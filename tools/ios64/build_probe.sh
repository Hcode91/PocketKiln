#!/bin/bash
# Builds ios64/tools/probe as a static Android (arm64) executable: run it on the phone, or on a PC under
# qemu-aarch64-static. usage: build_probe.sh <out>
set -e
NDK=${ANDROID_NDK_HOME:-$(ls -d /opt/android/ndk/* | tail -1)}
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang
CXX=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang++
R=$(cd "$(dirname "$0")/../.." && pwd)
$CC -O1 -c "$R/ios64/runtime/libsystem_direct.c" -o /tmp/ios64_direct.o
$CXX -std=c++17 -static -O1 "$R/ios64/tools/probe.cpp" "$R/ios64/loader/macho.cpp" "$R"/ios64/runtime/*.cpp /tmp/ios64_direct.o -ldl -o "${1:-probe}"
