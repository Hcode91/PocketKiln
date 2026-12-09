#!/bin/sh
# Builds OpenAL Soft (LGPL, a separate shared library) for the iPhone player's sound and puts
# libopenal.so in <out dir>. The player loads it at run time (ios/runtime/al.c).
# Usage: build_openal.sh <android-ndk-dir> <work dir> <out dir>      Needs cmake, ninja and git.
set -e
NDK=$1; WORK=$2; OUT=$3
TAG=1.24.1
mkdir -p "$WORK" "$OUT"
if [ ! -d "$WORK/openal-soft" ]; then
    git -c advice.detachedHead=false clone -q --depth 1 -b $TAG https://github.com/kcat/openal-soft.git "$WORK/openal-soft"
fi
if [ ! -f "$WORK/openal-build/libopenal.so" ]; then
    cmake -S "$WORK/openal-soft" -B "$WORK/openal-build" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
        -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=26 -DCMAKE_BUILD_TYPE=Release \
        -DALSOFT_UTILS=OFF -DALSOFT_EXAMPLES=OFF -DALSOFT_TESTS=OFF -DALSOFT_INSTALL=OFF \
        -DALSOFT_BACKEND_OPENSL=ON -DALSOFT_REQUIRE_OPENSL=ON -DALSOFT_BACKEND_OBOE=OFF \
        -DCMAKE_SHARED_LINKER_FLAGS="-Wl,-z,max-page-size=16384" > /dev/null
    ninja -C "$WORK/openal-build" > /dev/null
fi
cp "$WORK/openal-build/libopenal.so" "$OUT/"
"$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" "$OUT/libopenal.so"
echo "OpenAL Soft $TAG ready"
