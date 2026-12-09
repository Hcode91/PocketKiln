# Third-party software in PocketKiln

PocketKiln's own code is MIT licensed ([LICENSE](LICENSE)). The APK also includes these
components, each under its own licence:

| Component | Licence | Source |
| --- | --- | --- |
| Zydis x86 decoder (and Zycore) | MIT | https://github.com/zyantific/zydis |
| clang and lld (LLVM), Termux's Android builds, to build games on the phone | Apache-2.0 WITH LLVM-exception | https://github.com/llvm/llvm-project, https://github.com/termux/termux-packages |
| libc++, zlib, zstd, libxml2, libffi, libiconv (needed by clang, from Termux) | Apache-2.0 WITH LLVM-exception, Zlib, BSD-3-Clause, MIT, MIT, LGPL-2.1 | https://github.com/termux/termux-packages |
| AndroidX / Kotlin standard library | Apache-2.0 | https://developer.android.com, https://kotlinlang.org |
| OpenAL Soft, the iPhone games' sound (a separate shared library, unmodified) | LGPL-2.1-or-later | https://github.com/kcat/openal-soft |
| Khronos EGL/GLES headers (iPhone player) | MIT / Apache-2.0 | https://github.com/KhronosGroup |
| Icon shapes based on Google's Material icons | Apache-2.0 | https://github.com/google/material-design-icons |

clang, lld and their libraries are unmodified Termux builds; only their file names and the names
they use to find each other are changed (see `tools/android/termux_toolchain.py`), because Android
only lets an app run programs from its library folder.

The iPhone recompiler and player come from PocketPear's Compile to Native (same author),
included here under PocketKiln's MIT licence.

Game covers and achievement pictures aren't included: the app downloads them from Steam's public
store images onto the player's phone. iPhone games' covers are their own artwork, taken from the
player's `.ipa` on the phone. No game files or game code are included. Games are built on the player's phone from their own copy.
