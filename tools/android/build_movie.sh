#!/bin/sh
# Builds libkilnmovie.so (kiln/movie with FFmpeg's decoders for Bink, 1990s .avi films and the Xbox 360's XMA sound, LGPL-2.1, a shared library
# of its own)
# and puts it in <out dir>. The PS3 player loads it at run time to show a game's Bink movies itself, and the PC one
# for films played through DirectX Media (rt_amstream.cpp); XNA games' XMA sounds go through it too (xna_host.cpp).
# Usage: build_movie.sh <android-ndk-dir | host> <work dir> <out dir>      Needs git and make.
set -e
NDK=$1; WORK=$2; OUT=$3
TAG=n7.1.1
HERE=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$WORK" "$OUT"
WORK=$(cd "$WORK" && pwd)
if [ ! -d "$WORK/ffmpeg" ]; then
    git -c advice.detachedHead=false clone -q --depth 1 -b $TAG https://github.com/FFmpeg/FFmpeg.git "$WORK/ffmpeg"
fi
if [ "$NDK" = host ]; then
    CC=cc; STRIP=strip; CROSS=""; LDX=""
else
    BIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
    CC="$BIN/aarch64-linux-android26-clang"; STRIP="$BIN/llvm-strip"
    CROSS="--enable-cross-compile --target-os=android --arch=aarch64 --cc=$CC --nm=$BIN/llvm-nm --ar=$BIN/llvm-ar --ranlib=$BIN/llvm-ranlib --strip=$STRIP"
    LDX="-Wl,-z,max-page-size=16384"
fi
if [ ! -f "$WORK/ff/lib/libavcodec.a" ]; then
    mkdir -p "$WORK/ffbuild"
    (cd "$WORK/ffbuild" && "$WORK/ffmpeg/configure" --prefix="$WORK/ff" $CROSS \
        --disable-everything --disable-programs --disable-doc --disable-avdevice --disable-avfilter --disable-swscale \
        --disable-swresample --disable-network --disable-autodetect --disable-debug --disable-shared --enable-static --enable-pic \
        --enable-decoder=bink --enable-decoder=binkaudio_dct --enable-decoder=binkaudio_rdft --enable-demuxer=bink \
        --enable-demuxer=avi --enable-decoder=indeo2 --enable-decoder=indeo3 --enable-decoder=indeo4 --enable-decoder=indeo5 \
        --enable-decoder=cinepak --enable-decoder=msvideo1 --enable-decoder=msrle --enable-decoder=pcm_s16le --enable-decoder=pcm_u8 \
        --enable-decoder=adpcm_ms --enable-decoder=adpcm_ima_wav --enable-decoder=xma2 \
        --enable-protocol=file > /dev/null && make -j"$(nproc)" > /dev/null 2>&1 && make install > /dev/null)
fi
$CC -O2 -fPIC -shared -o "$OUT/libkilnmovie.so" "$HERE/kiln/movie/kiln_movie.c" "$HERE/kiln/movie/kiln_xma.c" -I"$WORK/ff/include" \
    -Wl,--exclude-libs,ALL -Wl,-Bsymbolic $LDX "$WORK/ff/lib/libavformat.a" "$WORK/ff/lib/libavcodec.a" "$WORK/ff/lib/libavutil.a" -lm
$STRIP "$OUT/libkilnmovie.so"
echo "libkilnmovie.so (FFmpeg $TAG's decoders) ready"
