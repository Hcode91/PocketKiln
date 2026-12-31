# Third-party software in PocketKiln

PocketKiln's own code is MIT licensed ([LICENSE](LICENSE)). The APK also includes these
components, each under its own licence. Because it includes mkxp-z (GPL), **the PocketKiln APK as a whole is
distributed under the GNU GPL v3** ([licenses/GPL-3.0.txt](licenses/GPL-3.0.txt)); PocketKiln's own source files stay
MIT. Anyone who gets the APK can get its full source: this repository at the commit the release was built from, plus
the sources linked below.

| Component | Licence | Source |
| --- | --- | --- |
| Zydis x86 decoder (and Zycore) | MIT | https://github.com/zyantific/zydis |
| clang and lld (LLVM), Termux's Android builds, to build games on the phone | Apache-2.0 WITH LLVM-exception | https://github.com/llvm/llvm-project, https://github.com/termux/termux-packages |
| libc++, zlib, zstd, libxml2, libffi, liblzma, libiconv, libandroid-glob (needed by clang, from Termux) | Apache-2.0 WITH LLVM-exception, Zlib, BSD-3-Clause, MIT, MIT, 0BSD, LGPL-2.1, BSD-3-Clause | https://github.com/termux/termux-packages |
| AndroidX / Kotlin standard library | Apache-2.0 | https://developer.android.com, https://kotlinlang.org |
| OpenAL Soft 1.24.1, the iPhone games' sound (a separate shared library, unmodified) | LGPL-2.1-or-later | https://github.com/kcat/openal-soft |
| vkd3d-shader 2.2, HLSL shader compiling and preprocessing for D3DX (a separate shared library, unmodified; its API headers in `third_party/vkd3d`) | LGPL-2.1-or-later | https://gitlab.winehq.org/wine/vkd3d |
| FFmpeg n7.1.1, a few of its decoders only: Bink for PS3 games' full-screen movies, 1990s .avi films, and the Xbox 360's XMA sound (inside `libkilnmovie.so`, a separate shared library with `kiln/movie/kiln_movie.c`; FFmpeg unmodified) | LGPL-2.1-or-later | https://ffmpeg.org |
| 989snd from OpenGOAL (the OpenGOAL Team / Ziemas): Sony's SCREAM sound driver for PS2 games' sound effects (`third_party/989snd`, changes listed in its README) | ISC | https://github.com/open-goal/jak-project |
| Khronos EGL/GLES headers (iPhone player) | MIT | https://github.com/KhronosGroup |
| ANGLE EGL extension headers (`Platform.h`, `eglext_angle.h`, iPhone player) | BSD-3-Clause | https://chromium.googlesource.com/angle/angle |
| stb_image, stb_image_write and stb_truetype (Sean Barrett; stb_truetype draws text in the iPhone player) | MIT or Unlicense (public domain) | https://github.com/nothings/stb |
| Apple Lossless decoder (`third_party/alac`, Apple), playing ALAC music in iPhone games (Asphalt 4) | Apache 2.0 (third_party/alac/LICENSE) | https://github.com/macosforge/alac |
| Icon shapes based on Google's Material icons | Apache-2.0 | https://github.com/google/material-design-icons |
| LZMA SDK decoders (Igor Pavlov), for unpacking GOG installers | Public domain | https://www.7-zip.org/sdk.html |
| libmspack (Stuart Caie), cabinet reader in `third_party/libmspack`, for taking the DLLs a game needs (such as the Visual C++ 2005 runtime) out of the redistributable installer that came with it | LGPL-2.1 | https://github.com/kyz/libmspack |
| Godot Engine 4.7.2 Android library, to run Godot games (with the third-party code listed in its COPYRIGHT.txt) | MIT (see Godot-COPYRIGHT.txt for its components) | https://github.com/godotengine/godot |
| Godot's GDExtension C header (`third_party/gdextension`, from godot-cpp) | MIT | https://github.com/godotengine/godot-cpp |
| JavaSteam 1.8.0 and its depot downloader, to sign in to Steam and download games the player owns | MIT | https://github.com/Longi94/JavaSteam |
| Protocol Buffers for Java (used by JavaSteam) | BSD-3-Clause | https://github.com/protocolbuffers/protobuf |
| SpongyCastle 1.58.0.0 (Bouncy Castle for Android), JavaSteam's cryptography on Android | Bouncy Castle licence (MIT-style) | https://github.com/rtyley/spongycastle |
| zstd-jni 1.5.7-6 (Android build), unpacks Steam downloads packed with zstd | BSD-2-Clause | https://github.com/luben/zstd-jni |
| XZ for Java 1.12, unpacks Steam downloads packed with LZMA (and .7z mods' LZMA streams) | 0BSD | https://github.com/tukaani-project/xz-java |
| OkHttp and Okio, Ktor, kotlinx.coroutines and kotlinx.serialization, Apache Commons Lang (used by JavaSteam) | Apache-2.0 | https://square.github.io/okhttp, https://ktor.io, https://github.com/Kotlin, https://commons.apache.org/lang |
| ZXing core, to draw the Steam sign-in QR code | Apache-2.0 | https://github.com/zxing/zxing |
| Apache Commons Compress 1.27.1, to unpack mods that come as .zip or .7z archives | Apache-2.0 | https://commons.apache.org/compress |
| mkxp-z (mkxp-z Reworked for Android v1.0.0, unmodified prebuilt arm64 libraries in `third_party/rgss-player`), to run RPG Maker XP / VX / VX Ace games | GPL-2.0-or-later (built with OpenSSL, so GPL-3.0 in practice) | https://github.com/BookerRues9/mkxp-z-android-reworked (tag v1.0.0), https://github.com/mkxp-z/mkxp-z |
| Ruby 3.1 (libruby.so, part of the RPG Maker player) | BSD-2-Clause or the Ruby licence | https://www.ruby-lang.org |
| SDL2_image, SDL2_ttf (with FreeType), SDL2_sound (part of the RPG Maker player) | Zlib (FreeType: FreeType Licence) | https://github.com/libsdl-org, https://freetype.org |
| OHRRPGCE (the player), to run OHRRPGCE games such as Axe Cop; built from source by `tools/android/build_ohrrpgce.sh` | MIT (dual GPL-2.0-or-later / MIT, used under MIT) | https://github.com/ohrrpgce/ohrrpgce |
| FreeBASIC runtime library (inside the OHRRPGCE player) | LGPL-2.1-or-later with a static-linking exception | https://github.com/freebasic/fbc |
| SDL 2.30 and SDL_mixer 2.8 (with libxmp-lite), for the OHRRPGCE and RPG Maker players | Zlib (libxmp-lite: MIT) | https://github.com/libsdl-org |
| PocketRelic's OUYA / 32-bit Android game support (`relic/` and `app/src/main/java/com/hcode91/pocketkiln/relic`): APK conversion and repairs, touch controls, cheat menu, saves, store, GameMaker engine | GPL-3.0-or-later | https://github.com/Hcode91/PocketRelic |
| PocketKiln's UPX unpacker (`kiln/src/upx.cpp`), written after UPX's own unpacker so that UPX-packed game DLLs (such as some games' `fmodex.dll`) can be recompiled | GPL-2.0-or-later | https://github.com/upx/upx |
| OpenXR headers (the stand-in headset for Quest games, `vr/runtime/openxr`) | Apache-2.0 or MIT | https://github.com/KhronosGroup/OpenXR-SDK |
| MediaPipe Tasks (finds hands for Camera VR; its models are downloaded when first used) and CameraX | Apache-2.0 | https://github.com/google-ai-edge/mediapipe, https://developer.android.com/jetpack/androidx/releases/camera |
| apksig (signs converted games) | Apache-2.0 | https://android.googlesource.com/platform/tools/apksig |
| smali / dexlib2 (reads and rewrites converted games' code) and Guava | BSD-3-Clause, Apache-2.0 | https://github.com/JesusFreke/smali, https://github.com/google/guava |
| bcdec 0.985 (`third_party/bcdec`), to decode BC6H and BC7 textures when the GPU doesn't take them | MIT or Unlicense | https://github.com/iOrange/bcdec |
| DXVK 3.2.1 (`third_party/dxvk`: its Direct3D 9, Direct3D 11, DXGI and Vulkan core, built natively as `libkilndxvk.so` for PC games' DXVK renderer). Changed for PocketKiln, each marked "PocketKiln": a window system of its own (`kiln/dxvk/wsi_kiln.cpp`), a custom Vulkan driver option in its loader, 2-byte WCHAR, one logger for the whole library, no EDID parsing, an optional 8-bit storage feature, frame statistics in the game's clock units, D3D9's GetImageFormatFeatures renamed; the other window systems, D3D8/10-only parts and OpenVR/OpenXR left out; its internal shaders compiled ahead of time (`third_party/dxvk/generated`) | zlib (licenses/DXVK-zlib.txt) | https://github.com/doitsujin/dxvk |
| dxbc-spirv (`third_party/dxvk/subprojects/dxbc-spirv`, DXVK's shader compiler) | MIT (licenses/dxbc-spirv-LICENSE.txt) | https://github.com/doitsujin/dxbc-spirv |
| Vulkan and SPIR-V headers (`third_party/dxvk/include/vulkan`, `third_party/dxvk/include/spirv`, as DXVK ships them) | Apache-2.0 or MIT | https://github.com/KhronosGroup |
| libadrenotools and liblinkernsbypass (`third_party/libadrenotools`, from commit 8fae8ce; its shim tools left out), to load custom Vulkan drivers under Android's Vulkan loader for the DXVK renderer | BSD-2-Clause (licenses/libadrenotools-BSD-2-Clause.txt) | https://github.com/bylaws/libadrenotools |
| libarchive 3.8.11 (`third_party/libarchive`, trimmed to its RAR reader), to install older GOG installers whose game is a RAR archive in the .bin parts | BSD-2-Clause (licenses/libarchive-BSD-2-Clause.txt) | https://github.com/libarchive/libarchive |
| stb_vorbis 1.25 (`third_party/stb/stb_vorbis.c`, Sean Barrett), decoding Ogg Vorbis for the FMOD 3 replacement | Public domain or MIT (its own header) | https://github.com/nothings/stb |
| stb_truetype 1.28 (`third_party/stb/stb_truetype.h`, Sean Barrett), drawing text for GDI games | Public domain or MIT (its own header) | https://github.com/nothings/stb |
| libtess2 (`third_party/libtess2`, SGI / Mikko Mononen), GLU's polygon tessellator for PC games (gluTess) | SGI Free Software License B 2.0 (licenses/libtess2-SGI-FreeB-2.0.txt) | https://github.com/memononen/libtess2 |
| xBRZ (`third_party/xbrz`, Zenju, as in PPSSPP), pixel-art upscaling for J2ME pictures and iPhone textures | GPL-3.0 (licenses/GPL-3.0.txt) | https://github.com/hrydgard/ppsspp/tree/master/ext/xbrz |
| hqx (`third_party/hqx`, Maxim Stepin / Cameron Zemek), hq2x/hq3x/hq4x upscaling for J2ME pictures | LGPL-2.1 (third_party/hqx/COPYING) | https://github.com/grom358/hqx |
| Arimo (`third_party/fonts`, The Arimo Project Authors), the text font for GDI games (Avernum 3) | SIL Open Font License 1.1 (licenses/Arimo-OFL-1.1.txt) | https://github.com/googlefonts/arimo |
| minimp3 (`third_party/minimp3`, lieff), decoding MP3 for the FMOD 3 replacement | CC0 1.0 (third_party/minimp3/LICENSE) | https://github.com/lieff/minimp3 |
| dx (dalvik-dx 16.0.1, repackaged by Jake Wharton): converts J2ME games' Java classes to Android code on the phone | Apache-2.0 | https://github.com/JakeWharton/dalvik-dx |
| Shizuku API (optional virtual controller and log capture) | Apache-2.0 | https://github.com/RikkaApps/Shizuku-API |
| dynarmic (32-bit ARM translator in the GameMaker engine) with {fmt}, mcl, oaknut, robin-map and Boost headers | 0BSD, MIT, MIT, MIT, MIT, BSL-1.0 | https://github.com/azahar-emu/dynarmic |
| Vita3K's shader recompiler, GXM helpers and texture decoders (`third_party/vita3k`, from Vita3K commit a674ce6, trimmed and adapted to build without the rest of Vita3K), for the PS Vita player's graphics; `vita/runtime/gxm.cpp`, which builds on it, is under the same licence | GPL-2.0-or-later | https://github.com/Vita3K/Vita3K |
| glslang's SPIR-V builder (`third_party/glslang-spirv`, used by Vita3K's shader recompiler) | BSD-3-Clause and others (see its LICENSE.txt) | https://github.com/KhronosGroup/glslang |
| SPIRV-Cross (`third_party/spirv-cross`), turns the Vita's shaders into OpenGL ES 3.2 GLSL | Apache-2.0 | https://github.com/KhronosGroup/SPIRV-Cross |
| {fmt} (`third_party/fmt`, used by Vita3K's code) | MIT | https://github.com/fmtlib/fmt |

The OUYA / 32-bit Android part's own notices, with each licence text, are in
[licenses/PocketRelic-third-party-notices.txt](licenses/PocketRelic-third-party-notices.txt) (also in the app: OUYA /
Android → ☰ → OUYA / Android licences).

The full licence texts are in [licenses/](licenses/), and the app includes them all (About PocketKiln →
Licences), together with the exact Termux package versions each build contains.

The LGPL libraries (OpenAL Soft, vkd3d-shader and libiconv) are unmodified, separate shared libraries
(`libopenal.so`, `libvkd3d-shader.so`, `libtx_iconv.so`), so they can be replaced. OpenAL Soft is built from its
1.24.1 tag (`tools/android/build_openal.sh`); vkd3d-shader from its vkd3d-2.2 tag (`tools/android/build_vkd3d.sh`); libiconv's source is in termux-packages, at the
version listed in the app. `libkilnmovie.so` is built from FFmpeg's n7.1.1 tag with only the decoders it needs
(`tools/android/build_movie.sh`), and can be replaced the same way.

clang, lld and their libraries are unmodified Termux builds; only their file names and the names
they use to find each other are changed (see `tools/android/termux_toolchain.py`), because Android
only lets an app run programs from its library folder.

The GOG installer reader (`kiln/src/inno.cpp`) is PocketKiln's own code. Its knowledge of the Inno Setup
file format comes from innoextract by Daniel Scharrer (zlib licence, https://constexpr.org/innoextract/),
which documents that format; no innoextract code is included.

InstallShield 3 installers (`kiln/src/is3.cpp`, PocketKiln's own code) are unpacked with blast by Mark Adler
(zlib licence, `third_party/blast`), which decompresses PKWARE DCL "implode" data.

Xbox Live Indie Games run on Microsoft's .NET runtime for Android (Mono, MIT licence), unmodified from its NuGet package
(`tools/android/build_xna.sh`). The XNA they were written for is PocketKiln's own code (`kiln/xna`): none of Microsoft's is included.

MPEG-1 videos in windowed PC games' MCI video windows are decoded with pl_mpeg by Dominic Szablewski (MIT licence,
`third_party/pl_mpeg`).

The iPhone recompiler and player come from PocketPear's Compile to Native (same author),
included here under PocketKiln's MIT licence.

Game covers and achievement pictures aren't included: the app downloads them from Steam's public
store images onto the player's phone. iPhone games' covers are their own artwork, taken from the
player's `.ipa` on the phone. No game files or game code are included. Games are built on the player's phone from their own copy.
