#!/bin/sh
# Builds vkd3d-shader (LGPL, a separate shared library) for D3DXCompileShader and D3DXAssembleShader's
# preprocessor, and puts libvkd3d-shader.so in <out dir>. The runtime loads it at run time
# (kiln/runtime/rt_d3dx9_shader.cpp).
# Usage: build_vkd3d.sh <android-ndk-dir> <work dir> <out dir>
# Needs git, autoconf, automake, libtool, make, bison, flex, perl, widl (wine64-tools) and the SPIR-V headers
# (spirv-headers, in /usr/include/spirv: only headers, nothing from them is linked in).
set -e
NDK=$1; WORK=$2; OUT=$3
TAG=vkd3d-2.2
mkdir -p "$WORK" "$OUT"
WORK=$(cd "$WORK" && pwd); OUT=$(cd "$OUT" && pwd)
TC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
if [ ! -d "$WORK/vkd3d" ]; then
    git -c advice.detachedHead=false clone -q --depth 1 -b $TAG https://gitlab.winehq.org/wine/vkd3d.git "$WORK/vkd3d"
    (cd "$WORK/vkd3d" && ./autogen.sh > /dev/null 2>&1)
fi
# widl: wine64-tools installs it as widl-stable (plain "widl" only comes with the full wine package)
WIDL=$(command -v widl || command -v widl-stable || { [ -x /usr/lib/wine/widl ] && echo /usr/lib/wine/widl; } || true)
[ -n "$WIDL" ] || { echo "widl not found (install wine64-tools)"; exit 1; }
B="$WORK/vkd3d-android"
if [ ! -f "$B/.libs/libvkd3d-shader.so" ]; then
    mkdir -p "$B" "$WORK/inc"
    ln -sfn /usr/include/spirv "$WORK/inc/spirv"
    (cd "$B" && "$WORK/vkd3d/configure" --host=aarch64-linux-android \
        CC="$TC/aarch64-linux-android26-clang" AR="$TC/llvm-ar" RANLIB="$TC/llvm-ranlib" STRIP="$TC/llvm-strip" \
        WIDL="$WIDL" CFLAGS="-O2" CPPFLAGS="-I$WORK/inc" LDFLAGS="-Wl,-z,max-page-size=16384" \
        --disable-doxygen-doc --disable-tests --disable-demos --without-ncurses --without-xcb --without-spirv-tools \
        --without-opengl > configure.log 2>&1) || { tail -30 "$B/configure.log"; exit 1; }
    # headers generated from IDL and grammar files first (the library target doesn't depend on them)
    (cd "$B" && make -s include/private/spirv_grammar.h include/private/vkd3d_version.h \
        $(printf 'kiln-widl:\n\t@echo $(widl_headers)\n' | make -s -f Makefile -f - kiln-widl) > make.log 2>&1 && \
        make -s -j"$(nproc)" libvkd3d-shader.la >> make.log 2>&1) || { tail -30 "$B/make.log"; exit 1; }
fi
cp "$B/.libs/libvkd3d-shader.so" "$OUT/libvkd3d-shader.so"
"$TC/llvm-strip" "$OUT/libvkd3d-shader.so"
echo "vkd3d-shader ($TAG) ready"
