# RPG Maker XP / VX / VX Ace player (mkxp-z)

The arm64 libraries in `arm64-v8a/` run RPG Maker XP, VX and VX Ace games in PocketKiln (`RgssGameActivity`). They
are unmodified copies of the libraries in release v1.0.0 of mkxp-z Reworked for Android (the same build RPG Pocket
ships, already run on a Galaxy S23):

- project: https://github.com/BookerRues9/mkxp-z-android-reworked
- source of these binaries: tag `v1.0.0`, commit `b8e881a271c258d33ee3e1c7f679a30e8ff9d59f`
  (mkxp-z native sources in `app/jni/mkxp-z`, with its build scripts and dependency recipe in `app/jni`)
- based on https://github.com/mkxp-z/mkxp-z

PocketKiln uses its own SDL2 (built from source by `tools/android/build_ohrrpgce.sh`), OpenAL Soft
(`tools/android/build_openal.sh`), and `libc++_shared.so` (from Godot's newer NDK 29 AAR, so `libgodot_android.so`
isn't shadowed by an older NDK's C++ runtime) in their place; the player needs nothing those don't have.

| file | SHA-256 |
|---|---|
| libmkxp-z.so | 5d83f2575e7f34875a0a0ab1704e323dc031b30ed59f4075ec16f91483977f44 |
| libruby.so | 058f4e510b9a7b2823374cbe7081dc84f53811020c81e3e10c0ca3390fa61da0 |
| libSDL2_image.so | 8b10427414327dbb4e84844d9bfec9d6aecd664b02a98e597e93dbae559957bc |
| libSDL2_ttf.so | b3662056e1c97202607721455db032923951dc87aeabfa2866dc835afebc406c |
| libSDL2_sound.so | ec584af05b29ccd3f377e9553e2cf28e5aafb26489592cbc398f51e5dc9ba5d6 |

CI checks these hashes before every build (`SHA256SUMS`).

## Licences

- mkxp-z: GNU GPL v2 or later. Built with HTTPS support (OpenSSL, Apache 2.0), so in practice GPL v3.
- Ruby 3.1 (libruby.so): Ruby's licence (BSD-2-Clause or the Ruby licence).
- SDL2_image, SDL2_ttf, SDL2_sound: zlib. FreeType inside SDL2_ttf: FreeType Licence. libc++: Apache 2.0 with LLVM
  exceptions.

Because the APK contains mkxp-z, **the PocketKiln APK as a whole is distributed under the GNU GPL v3**. PocketKiln's
own source files stay under the MIT licence (see `LICENSE`); MIT code can be part of a GPL program. Anyone who gets
the APK can get its full source: this repository, at the commit the release was built from, plus the mkxp-z source
above.
