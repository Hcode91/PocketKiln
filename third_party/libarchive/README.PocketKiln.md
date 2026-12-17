# libarchive (trimmed)

libarchive 3.8.11 (https://github.com/libarchive/libarchive, tag v3.8.11), BSD-2-Clause (see COPYING).
Only what reading RAR archives needs is kept: the RAR format reader, PPMd, and the core read and entry code, built
by kiln/CMakeLists.txt (kiln_archive) without libarchive's own build system. Unchanged except:

- `config_linux.h` and `config_android.h` are the `config.h` libarchive's CMake build generates (all optional
  libraries off) for desktop Linux and for Android arm64 (API 29); `config.h` picks one
- `android_lf.h` comes from libarchive's `contrib/android/include`
