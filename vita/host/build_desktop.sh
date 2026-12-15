#!/bin/sh
# Builds the PS Vita player for a Linux desktop (vita-run), for testing games without a phone.
# Needs: gcc/g++ (C++23), EGL and GLES 3 (Mesa: libegl1-mesa-dev libgles2-mesa-dev), Vulkan (libvulkan-dev; mesa-vulkan-drivers
# has lavapipe for VITA_RENDERER=vulkan), zlib.
# usage: vita/host/build_desktop.sh <build folder>
# A game: kiln-ios-recomp --vita eboot.elf <gen>, then build <gen>/*.c into game.so with -I vita/runtime -fPIC -shared.
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:-build-vita}
mkdir -p "$OUT/obj"
TP=$ROOT/third_party
RT=$ROOT/vita/runtime
INC="-I$RT -I$TP/vita3k/include -I$TP/glslang-spirv -I$TP/spirv-cross -I$TP/fmt/include"
JOBS=$(nproc)
SRCS="$(ls $TP/vita3k/src/shader/*.cpp $TP/vita3k/src/shader/translator/*.cpp $TP/vita3k/src/gxm/*.cpp $TP/vita3k/src/renderer/*.cpp)
$TP/glslang-spirv/SPIRV/SpvBuilder.cpp $TP/glslang-spirv/SPIRV/SpvPostProcess.cpp $TP/glslang-spirv/SPIRV/InReadableOrder.cpp
$TP/glslang-spirv/SPIRV/Logger.cpp $TP/glslang-spirv/SPIRV/disassemble.cpp $TP/glslang-spirv/SPIRV/doc.cpp
$TP/spirv-cross/spirv_cross.cpp $TP/spirv-cross/spirv_parser.cpp $TP/spirv-cross/spirv_cross_parsed_ir.cpp
$TP/spirv-cross/spirv_cfg.cpp $TP/spirv-cross/spirv_glsl.cpp $TP/fmt/src/format.cc $RT/gxm.cpp"
echo "$SRCS" | tr ' ' '\n' | grep . | xargs -P "$JOBS" -I{} sh -c \
    'o="$0/obj/$(echo {} | md5sum | cut -c1-12).o"; [ "$o" -nt {} ] || g++ -std=c++23 -O2 -g -fPIC -DNDEBUG -w $1 -c {} -o "$o"' "$OUT" "$INC"
for f in core kernel libc io misc nids platform_desktop; do gcc -std=gnu11 -O1 -g -fPIC -w -I$RT -c $RT/$f.c -o "$OUT/obj/$f.o"; done
gcc -std=gnu11 -O1 -g -fPIC -w -I$RT -c $ROOT/ios/runtime/neon.c -o "$OUT/obj/neon.o"
gcc -std=gnu11 -O1 -g -c $ROOT/vita/host/vita_run.c -o "$OUT/obj/vita_run.o"
g++ -rdynamic -o "$OUT/vita-run" "$OUT"/obj/*.o -lEGL -lGLESv2 -lvulkan -lz -lm -ldl -lpthread
echo "built $OUT/vita-run"
