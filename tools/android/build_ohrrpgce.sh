#!/usr/bin/env bash
# Builds the OHRRPGCE player (the engine games like Axe Cop are made with) for 64-bit Android, from source:
# libohrrpgce.so plus the SDL2 and SDL2_mixer libraries it runs on.
#
# The engine is written in FreeBASIC. FreeBASIC's own compiler turns it into C (the engine's build does this with
# "android-source": transpiledir=), which the NDK then compiles together with FreeBASIC's runtime library (also
# built here with the NDK). The engine is dual-licensed GPLv2+ / MIT; PocketKiln uses it under the MIT licence.
# FreeBASIC's runtime library is LGPL with a static-linking exception; SDL2 and SDL2_mixer are zlib.
#
#  1. FreeBASIC 1.10.1 (the released compiler) builds the current FreeBASIC compiler, which knows Android
#  2. that compiler's runtime library is built for android-aarch64 with the NDK
#  3. SDL2 and SDL2_mixer (Ogg, MP3, MIDI and tracker music, all built in) are built with the NDK
#  4. the engine is transpiled (debug=1: optimised, without -exx, whose computed gotos clang can't compile)
#  5. tools/android/ohrrpgce/CMakeLists.txt compiles it into libohrrpgce.so
#
# SDL2's Java side (app/src/main/java/org/libsdl/app) is from the same SDL2 commit as SDL_COMMIT: update both together.
#
# Their licence notices go into app/toolchain-notices (beside the jniLibs folder's parent), shown in the app.
#
# Usage: build_ohrrpgce.sh <android ndk> <cache dir> <output jniLibs dir (arm64-v8a)>
set -euo pipefail

OHR_COMMIT=aa8f47deb6570770a2cd6f933a2986bb74ca314f     # OHRRPGCE, 2026-12-04
OHR_REVISION=14348                                      # its revision number (nightly 2026.12.05)
FBC_COMMIT=eff8f6c6e8a4bd064da5c288e7cf05b1f8096cc2     # FreeBASIC, 2026-12-12 (1.20.0 in development)
FBC_BOOT=1.10.1
SDL_COMMIT=0aef2c3612294b8ed4fb9626b8426f4c9c835c6d     # SDL 2.30.12 (release-2.30.x)
MIXER_COMMIT=6581297b7b09b2fa0228501ae1c4cbdc073b1f2c   # SDL_mixer 2.8 (release-2.8.x)
XMP_COMMIT=8201d26cf933688a8be64292457c429fd8e654ab     # libxmp 4.6.0, for SDL_mixer's tracker music

NDK=$1
CACHE=$(realpath -m "$2")
OUT=$(realpath -m "$3")   # absolute: the build below runs from inside the cache folder
HERE=$(cd "$(dirname "$0")" && pwd)
KEY="touchmenus1-$OHR_COMMIT-$FBC_COMMIT-$SDL_COMMIT-$MIXER_COMMIT-$(cat "$HERE/ohrrpgce/"* | sha1sum | cut -c1-12)"
DONE="$CACHE/done-$KEY"

fetch() {   # fetch <repo url> <commit> <dir>: just that commit
    rm -rf "$3"
    git init -q "$3"
    git -C "$3" fetch -q --depth 1 "$1" "$2"
    git -C "$3" checkout -q FETCH_HEAD
}

if [ ! -f "$DONE" ]; then
    rm -rf "$CACHE"
    mkdir -p "$CACHE"
    cd "$CACHE"
    TC=(-DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a
        -DANDROID_PLATFORM=android-24 -DCMAKE_BUILD_TYPE=Release -G Ninja)
    NDKB="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"

    # 1. FreeBASIC: the released compiler, to build the current one
    curl -sSfL --retry 4 -o fbc-boot.tar.gz \
        "https://sourceforge.net/projects/fbc/files/FreeBASIC-$FBC_BOOT/Binaries-Linux/FreeBASIC-$FBC_BOOT-ubuntu-22.04-x86_64.tar.gz/download"
    tar xzf fbc-boot.tar.gz
    BOOT="$CACHE/FreeBASIC-$FBC_BOOT-ubuntu-22.04-x86_64/bin"
    fetch https://github.com/freebasic/fbc.git "$FBC_COMMIT" fbc
    (cd fbc && echo "prefix=$CACHE/fbc-install" > config.mk && PATH="$BOOT:$PATH" make -j"$(nproc)" compiler \
        && PATH="$BOOT:$PATH" make install-compiler install-includes)
    # 2. its runtime library for 64-bit Android
    (cd fbc && PATH="$CACHE/fbc-install/bin:$PATH" make -j"$(nproc)" rtlib TARGET=aarch64-linux-android \
        CC="$NDKB/aarch64-linux-android24-clang" AR="$NDKB/llvm-ar")

    # 3. SDL2 and SDL2_mixer
    fetch https://github.com/libsdl-org/SDL.git "$SDL_COMMIT" sdl
    cmake -S sdl -B sdl-build "${TC[@]}" -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST=OFF
    ninja -C sdl-build
    cmake --install sdl-build --prefix "$CACHE/sdl-install"
    fetch https://github.com/libsdl-org/SDL_mixer.git "$MIXER_COMMIT" mixer
    fetch https://github.com/libsdl-org/libxmp.git "$XMP_COMMIT" mixer/external/libxmp
    cmake -S mixer -B mixer-build "${TC[@]}" -DCMAKE_FIND_ROOT_PATH="$CACHE/sdl-install" \
        -DSDL2_DIR="$CACHE/sdl-install/lib/cmake/SDL2" -DSDL2MIXER_VENDORED=ON -DSDL2MIXER_SAMPLES=OFF \
        -DSDL2MIXER_VORBIS=STB -DSDL2MIXER_MP3_MINIMP3=ON -DSDL2MIXER_MP3_MPG123=OFF -DSDL2MIXER_MIDI_TIMIDITY=ON \
        -DSDL2MIXER_MIDI_FLUIDSYNTH=OFF -DSDL2MIXER_MOD=ON -DSDL2MIXER_MOD_XMP=ON -DSDL2MIXER_MOD_XMP_LITE=ON \
        -DSDL2MIXER_MOD_MODPLUG=OFF -DSDL2MIXER_OPUS=OFF -DSDL2MIXER_FLAC=OFF -DSDL2MIXER_WAVPACK=OFF -DSDL2MIXER_GME=OFF
    ninja -C mixer-build

    # 4. the engine, transpiled to C
    pip install --quiet scons==4.9.1
    fetch https://github.com/ohrrpgce/ohrrpgce.git "$OHR_COMMIT" ohr
    echo "Revision: $OHR_REVISION" > ohr/revision.txt   # (a one-commit checkout has no history to count)
    # on a touch screen the game's menus always take taps: the engine only reads the mouse in menus when the game
    # turned on its "Mouse support on menus" setting, which older games (Axe Cop) have off. The arrow keys and the
    # on-screen buttons still work as before.
    grep -rl --include='*.bas' --include='*.rbas' 'get_gen_bool("/mouse/mouse_menus")' ohr \
        | xargs sed -i 's|get_gen_bool("/mouse/mouse_menus")|YES|g'
    (cd ohr && PATH="$CACHE/fbc-install/bin:$PATH" scons -j"$(nproc)" android-source=1 arch=arm64 gfx=sdl2 \
        music=sdl2 debug=1 transpiledir="$CACHE/ohr-c" game)

    # 5. compiled for Android
    cmake -S "$HERE/ohrrpgce" -B ohr-build "${TC[@]}" -DANDROID_STL=c++_static -DTX="$CACHE/ohr-c" \
        -DFBLIB="$CACHE/fbc/lib/freebasic/android-aarch64" -DSDLPFX="$CACHE/sdl-install" \
        -DMIXLIB="$CACHE/mixer-build/libSDL2_mixer.so"
    ninja -C ohr-build

    mkdir -p libs notices
    cp ohr-build/libohrrpgce.so sdl-build/libSDL2.so mixer-build/libSDL2_mixer.so libs/
    { echo "OHRRPGCE (the player), https://github.com/ohrrpgce/ohrrpgce commit $OHR_COMMIT,"
      echo "dual-licensed GPLv2+ and MIT; used here under the MIT licence:"; echo
      sed -n '/MIT License/,/SOFTWARE\./p' ohr/LICENSE-binary.txt; } > notices/OHRRPGCE.txt
    { echo "FreeBASIC runtime library, https://github.com/freebasic/fbc commit $FBC_COMMIT"; echo
      sed -n '/libfbgfxmt) are licensed/,/exception statement from your version/p' fbc/readme.txt; echo
      cat fbc/doc/lgpl.txt; } > notices/FreeBASIC-runtime.txt
    { echo "SDL 2.30, https://github.com/libsdl-org/SDL commit $SDL_COMMIT"; echo; cat sdl/LICENSE.txt; } > notices/SDL2.txt
    { echo "SDL_mixer 2.8, https://github.com/libsdl-org/SDL_mixer commit $MIXER_COMMIT"; echo; cat mixer/LICENSE.txt; echo
      echo "libxmp-lite (tracker music in SDL_mixer), commit $XMP_COMMIT:"; echo
      sed -n '/^LICENSE/,$p' mixer/external/libxmp/lite/README; } > notices/SDL2_mixer.txt
    # only the libraries and notices are kept in the cache
    find "$CACHE" -mindepth 1 -maxdepth 1 ! -name libs ! -name notices -exec rm -rf {} +
    touch "$DONE"
fi
mkdir -p "$OUT"
cp "$CACHE"/libs/*.so "$OUT/"
NOTICES="$(dirname "$(dirname "$(realpath -m "$OUT")")")/toolchain-notices"
mkdir -p "$NOTICES"
cp "$CACHE"/notices/*.txt "$NOTICES/"
echo "OHRRPGCE player for Android: $(sha1sum "$OUT/libohrrpgce.so")"
