#!/usr/bin/env bash
# Builds Godot's Android engine library (libgodot_android.so) from Godot's source, for running Godot games.
#
# The engine published on Maven Central (org.godotengine:godot) is built with path overrides disabled, which on
# Android means it only runs a game packed inside the APK: `--main-pack` with a file anywhere else is refused. A
# PocketKiln game lives in the app's own storage, so the library is built from the same Godot version's source with
# `disable_path_overrides=no` and replaces the Maven one in the APK (app/build.gradle.kts). Everything else (the
# Java/Kotlin side, resources) still comes from the Maven package of the same version, which matches it.
#
# Usage: build_godot.sh <android sdk> <cache dir> <output jniLibs dir (arm64-v8a)>
set -euo pipefail

VERSION=4.7.2-stable
NDK_VERSION=29.0.14206865   # the NDK this Godot version builds with (platform/android/detect.py)
SDK=$1
CACHE=$2
OUT=$3

lib="$CACHE/libgodot_android-$VERSION.so"
if [ ! -f "$lib" ]; then
    mkdir -p "$CACHE"
    # (yes is cut off once sdkmanager is done, which pipefail would count as a failure: the NDK folder is checked instead)
    (yes 2>/dev/null || true) | "$SDK/cmdline-tools/latest/bin/sdkmanager" --sdk_root="$SDK" "ndk;$NDK_VERSION" | tail -n 3 || true
    if [ ! -d "$SDK/ndk/$NDK_VERSION" ]; then
        echo "The Android NDK $NDK_VERSION didn't install" >&2
        exit 1
    fi
    pip install --quiet scons==4.9.1
    src="$CACHE/godot-src"
    rm -rf "$src"
    mkdir -p "$src"
    curl -sSfL "https://github.com/godotengine/godot/archive/refs/tags/$VERSION.tar.gz" | tar xz -C "$src" --strip-components=1
    (cd "$src" && ANDROID_HOME="$SDK" scons platform=android target=template_release arch=arm64 \
        disable_path_overrides=no debug_symbols=no lto=none -j"$(nproc)")
    cp "$src/platform/android/java/lib/libs/release/arm64-v8a/libgodot_android.so" "$lib"
    rm -rf "$src"
fi
mkdir -p "$OUT"
cp "$lib" "$OUT/libgodot_android.so"
echo "Godot $VERSION Android library: $(sha1sum "$OUT/libgodot_android.so")"
