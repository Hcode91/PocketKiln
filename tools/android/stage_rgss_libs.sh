#!/usr/bin/env bash
# Stages the prebuilt RPG Maker player (mkxp-z) libraries for packaging into the APK.
#
# mkxp-z was built against an older Android NDK's libc++_shared.so than Godot 4.7.2 (NDK 29).
# Putting both under the same name causes one player to fail (missing symbols in Godot, or ABI
# crash in mkxp-z). Because the two players run in separate processes (":rgss" vs ":godot"), we
# rename mkxp-z's copy to librgss_cxx_shared.so and retarget mkxp-z and SDL2_ttf to it with
# patchelf, keeping third_party/rgss-player/ unmodified in git and leaving libc++_shared.so to
# Godot's NDK 29 AAR.
#
# Usage: stage_rgss_libs.sh <src arm64-v8a dir> <dst arm64-v8a dir>
set -euo pipefail

SRC=$1
DST=$2

rm -rf "$DST"
mkdir -p "$DST"

for f in "$SRC"/*.so; do
    base=$(basename "$f")
    if [ "$base" = "libc++_shared.so" ]; then
        cp "$f" "$DST/librgss_cxx_shared.so"
    else
        cp "$f" "$DST/$base"
    fi
done

patchelf --set-soname librgss_cxx_shared.so "$DST/librgss_cxx_shared.so"
for lib in libmkxp-z.so libSDL2_ttf.so; do
    patchelf --replace-needed libc++_shared.so librgss_cxx_shared.so "$DST/$lib"
done
