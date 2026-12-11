# Third-party software in PocketKiln

PocketKiln's own code is MIT licensed ([LICENSE](LICENSE)). The APK also includes these
components, each under its own licence:

| Component | Licence | Source |
| --- | --- | --- |
| Zydis x86 decoder (and Zycore) | MIT | https://github.com/zyantific/zydis |
| clang and lld (LLVM), Termux's Android builds, to build games on the phone | Apache-2.0 WITH LLVM-exception | https://github.com/llvm/llvm-project, https://github.com/termux/termux-packages |
| libc++, zlib, zstd, libxml2, libffi, liblzma, libiconv, libandroid-glob (needed by clang, from Termux) | Apache-2.0 WITH LLVM-exception, Zlib, BSD-3-Clause, MIT, MIT, 0BSD, LGPL-2.1, BSD-3-Clause | https://github.com/termux/termux-packages |
| AndroidX / Kotlin standard library | Apache-2.0 | https://developer.android.com, https://kotlinlang.org |
| OpenAL Soft 1.24.1, the iPhone games' sound (a separate shared library, unmodified) | LGPL-2.1-or-later | https://github.com/kcat/openal-soft |
| vkd3d-shader 2.2, HLSL shader compiling and preprocessing for D3DX (a separate shared library, unmodified; its API headers in `third_party/vkd3d`) | LGPL-2.1-or-later | https://gitlab.winehq.org/wine/vkd3d |
| Khronos EGL/GLES headers (iPhone player) | MIT | https://github.com/KhronosGroup |
| ANGLE EGL extension headers (`Platform.h`, `eglext_angle.h`, iPhone player) | BSD-3-Clause | https://chromium.googlesource.com/angle/angle |
| stb_image and stb_image_write (Sean Barrett) | MIT or Unlicense (public domain) | https://github.com/nothings/stb |
| Icon shapes based on Google's Material icons | Apache-2.0 | https://github.com/google/material-design-icons |
| LZMA SDK decoders (Igor Pavlov), for unpacking GOG installers | Public domain | https://www.7-zip.org/sdk.html |
| Godot Engine 4.7.2 Android library, to run Godot games (with the third-party code listed in its COPYRIGHT.txt) | MIT (see Godot-COPYRIGHT.txt for its components) | https://github.com/godotengine/godot |
| Godot's GDExtension C header (`third_party/gdextension`, from godot-cpp) | MIT | https://github.com/godotengine/godot-cpp |
| JavaSteam 1.8.0 and its depot downloader, to sign in to Steam and download games the player owns | MIT | https://github.com/Longi94/JavaSteam |
| Protocol Buffers for Java (used by JavaSteam) | BSD-3-Clause | https://github.com/protocolbuffers/protobuf |
| SpongyCastle 1.58.0.0 (Bouncy Castle for Android), JavaSteam's cryptography on Android | Bouncy Castle licence (MIT-style) | https://github.com/rtyley/spongycastle |
| zstd-jni 1.5.7-6 (Android build), unpacks Steam downloads packed with zstd | BSD-2-Clause | https://github.com/luben/zstd-jni |
| XZ for Java 1.12, unpacks Steam downloads packed with LZMA | 0BSD | https://github.com/tukaani-project/xz-java |
| OkHttp and Okio, Ktor, kotlinx.coroutines and kotlinx.serialization, Apache Commons Lang (used by JavaSteam) | Apache-2.0 | https://square.github.io/okhttp, https://ktor.io, https://github.com/Kotlin, https://commons.apache.org/lang |
| ZXing core, to draw the Steam sign-in QR code | Apache-2.0 | https://github.com/zxing/zxing |

The full licence texts are in [licenses/](licenses/), and the app includes them all (About PocketKiln →
Licences), together with the exact Termux package versions each build contains.

The LGPL libraries (OpenAL Soft, vkd3d-shader and libiconv) are unmodified, separate shared libraries
(`libopenal.so`, `libvkd3d-shader.so`, `libtx_iconv.so`), so they can be replaced. OpenAL Soft is built from its
1.24.1 tag (`tools/android/build_openal.sh`); vkd3d-shader from its vkd3d-2.2 tag (`tools/android/build_vkd3d.sh`); libiconv's source is in termux-packages, at the
version listed in the app.

clang, lld and their libraries are unmodified Termux builds; only their file names and the names
they use to find each other are changed (see `tools/android/termux_toolchain.py`), because Android
only lets an app run programs from its library folder.

The GOG installer reader (`kiln/src/inno.cpp`) is PocketKiln's own code. Its knowledge of the Inno Setup
file format comes from innoextract by Daniel Scharrer (zlib licence, https://constexpr.org/innoextract/),
which documents that format; no innoextract code is included.

The iPhone recompiler and player come from PocketPear's Compile to Native (same author),
included here under PocketKiln's MIT licence.

Game covers and achievement pictures aren't included: the app downloads them from Steam's public
store images onto the player's phone. iPhone games' covers are their own artwork, taken from the
player's `.ipa` on the phone. No game files or game code are included. Games are built on the player's phone from their own copy.
