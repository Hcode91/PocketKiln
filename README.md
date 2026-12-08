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
| 1. Analyse | Map every function, switch table, vtable and API call in the game | ✅ working |
| 2. Recompile | Translate x86 code (integer, x87 FPU, MMX, SSE/SSE2) to C | ✅ working (desktop-verified) |
| 3. Runtime | Win32 + Direct3D 9 on OpenGL ES 3, DirectSound mixer → AAudio, XInput ← touch/gamepad | ✅ working on desktop, Android layer built |
| 4. On-device compile | Compile the generated C to ARM64 on the phone with bundled clang | ⏳ next |
| 5. Play | Launch from the library or a home-screen shortcut | ✅ Play button (personal builds) |

Sonic Adventure DX (Steam) boots through the logos, title screen and attract-mode demo on the
desktop test harness. Known gaps: the intro movie (Sofdec) shows green frames.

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

## How it works

1. **Analyse** the game's `.exe`: recursive-descent disassembly plus vtable, callback and
   switch-table discovery finds every function (24,000+ for SADX).
2. **Recompile** each function to C. Registers live in a `KCpu` struct, the 32-bit guest address
   space is one 4 GB host mapping, flags are computed lazily, and every guest call is a C call.
3. **Run** against the runtime, which implements the Windows APIs, Direct3D 9 (on GLES 3, with a
   shader-model-3 → GLSL translator), DirectSound, XInput and DirectInput natively. Games with their
   own stack-switching task systems get host fibers (see `games/*.json` → `hle`).

`tests/difftest` checks the recompiler against the Unicorn x86 emulator on real instructions taken
from the game, with random register and memory states.

## Layout

```
kiln/              native core (C++17), shared by the app and the host tools
  src/pe.cpp       PE32 loader
  src/analyse.cpp  x86 function discovery
  src/recomp.cpp   x86 -> C translator
  runtime/         Win32 / D3D9 / audio / input replacement + fibers
  host/            desktop test runner (headless EGL, PNG frame dumps)
  tools/           kiln-analyse, kiln-recomp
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

## Desktop test run

```
cmake -S kiln -B build-host -DCMAKE_BUILD_TYPE=Release -DKILN_GL_INCLUDE=<dir with EGL/GLES3 headers>
cmake --build build-host --target kiln-recomp
./build-host/kiln-recomp "game.exe" out/ games/sadx-steam.json
# compile out/*.c into libgame.a, then configure with -DKILN_GAME_LIB=libgame.a and build kiln-run
KILN_CONFIG=games/sadx-steam.json KILN_MAX_FRAMES=600 ./build-host/kiln-run game.exe <game dir> <save dir>
```

## Legal

PocketKiln is not affiliated with or endorsed by any game publisher. All game
names are trademarks of their respective owners and are used only to identify
compatible software.

Code in this repository is MIT licensed. Zydis is MIT licensed.

## Starting a game from another app

Launchers and frontends can start an installed game directly:

- Intent action `com.hcode91.pocketkiln.PLAY` with the string extra `game_id` (for example `sadx-steam`), or
- the link `pocketkiln://play/<game id>`, for example `pocketkiln://play/sadx-steam`.

If the game hasn't been added on the phone yet, PocketKiln opens its library and says so.
