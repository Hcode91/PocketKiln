# PocketKiln

PocketKiln turns games you own into **native Android code** using static
recompilation. The game's original machine code is translated to C and compiled
to ARM64 on your phone. No emulator or JIT runs the game's code while you play.

Everything happens inside the app, from your own game files. Recompiled games stay
in the app's private storage and launch from the app's library.

> **No game files, game code or anything derived from them is in this repository,
> and none will ever be accepted.** You must supply your own legally owned copy.
> Recompiled games are for your personal use only. Don't share them.

## Status

| Stage | What it does | Status |
|---|---|---|
| 1. Analyse | Map every function, switch table and API call in the game | ✅ working |
| 2. Recompile | Translate x86 code (incl. x87 FPU) to C, compile to ARM64 with bundled clang | ⏳ next |
| 3. Runtime | Native Direct3D 9 → Vulkan, DirectSound → Oboe, XInput → Android input, touch controls | ⏳ planned |
| 4. Play | Launch from the library or a home-screen shortcut | ⏳ planned |

## Platforms

| Platform | Status |
|---|---|
| Windows PC (32-bit x86) | In progress |

More platforms will be added as separate modules.

## Supported games

| Game | Version | Config |
|---|---|---|
| Sonic Adventure DX | Steam (2014 build) | [`games/sadx-steam.json`](games/sadx-steam.json) |

Each config only identifies the game (file name + SHA-1) and lists any fixes the
recompiler needs. If your copy doesn't match, the app tells you its SHA-1.

## Layout

```
kiln/              native core (C++17), shared by the app and the host tools
  src/pe.cpp       PE32 loader
  src/analyse.cpp  x86 function discovery (recursive descent, switch tables,
                   data-pointer and gap scans)
  tools/           host command-line tools (kiln-analyse)
app/               Android app (Kotlin + JNI)
games/             per-game configs (identification only)
third_party/zydis  x86 decoder (MIT, git submodule)
```

## Building

GitHub Actions builds the APK on every push (see the **Actions** tab, artifact
`PocketKiln-apk`). To build the host analyser on a PC:

```
git clone --recursive https://github.com/Hcode91/PocketKiln
cmake -S kiln -B build-host -DCMAKE_BUILD_TYPE=Release
cmake --build build-host --target kiln-analyse
./build-host/kiln-analyse "path/to/game.exe" report.json functions.tsv
```

## Legal

PocketKiln is not affiliated with or endorsed by any game publisher. All game
names are trademarks of their respective owners and are used only to identify
compatible software.

Code in this repository is MIT licensed. Zydis is MIT licensed.
