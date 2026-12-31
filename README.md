<img src="docs/icon.png" width="128" alt="PocketKiln icon">

# PocketKiln

PocketKiln turns PC, iPhone, PS2, PS3 and PS Vita games you own into **native Android code** using static
recompilation. The game's original machine code is translated to C and compiled to
ARM64. No emulator or JIT runs the game's code while you play (only code a game makes for itself as it runs, such as an
old Unity game's scripts, is translated then).

Recompiled games stay in the app's private storage and launch from the app's library.

PocketKiln also plays **OUYA and other old 32-bit Android games** (from PocketRelic, see below). These work differently:
they aren't recompiled, but converted so they install and run on a modern phone.

> **No game files, game code or anything derived from them is in this repository,
> and none will ever be accepted.** You must supply your own legally owned copy.
> Recompiled games are for your personal use only. Don't share them.

> **Alpha.** Expect rough edges. Bug reports with the in-app log are welcome.

## Status

| Stage | What it does | Status |
|---|---|---|
| 1. Analyse | Map every function, switch table, vtable and API call in the game | ✅ working |
| 2. Recompile | Translate x86 code (integer, x87 FPU, MMX, SSE/SSE2) to C | ✅ working |
| 3. Runtime | Win32 + Direct3D 9 on OpenGL ES 3, DirectSound mixer → AAudio, XInput ← touch/gamepad | ✅ working on Android |
| 4. On-device compile | Compile the generated C to ARM64 on the phone with a bundled compiler | ✅ working |
| 5. Play | Launch from the library, a home-screen shortcut or another app | ✅ working |

**Sonic Adventure DX (Steam)** plays well in testing on a Galaxy S23, including the
intro movie, menus, sound and achievements, at 60 fps most of the time with drops in
the busiest scenes.

**SWAT 4 (GOG Gold Edition)** (new in 0.12.0): the base game, and from 0.13.0 its expansion
The Stetchkov Syndicate, each from the GOG installer. Unreal Engine 2 games split over many DLLs:
the exe and its engine and game DLLs are recompiled together. They fill the screen at the phone's
shape with a wider view, and have gesture touch controls.

**The Witcher: Enhanced Edition (GOG)** (work in progress, not playable yet): the exe and the DLLs it ships
(its own CommonLibs, Miles Sound System, Bink, and the Visual C++ 2005 runtime, taken out of the redistributable in
GOG's `__redist` folder on the phone) are recompiled together. Its compiled D3DX effects run through a D3DX effects
framework written for PocketKiln. It gets as far as starting Direct3D 9 and its sound in testing so far.

**iPhone games** (new in 0.7.0): Marble Blast Mobile, Glyder 2 (iPad) and Battlefield: Bad
Company 2 from your own `.ipa` files. These were first tested natively in
[PocketPear](https://github.com/Hcode91/PocketPear)'s Compile to Native, whose recompiler and
player PocketKiln now includes (the recompiler ported to C++, writing exactly the same code).

**Wii U HTML5 games** (new, first test): 3Souls, from your own dump of the Wii U eShop game (and its
update). Wii U web games were written for the Nintendo Web Framework; PocketKiln runs the game's own files in
a web view with a stand-in for the framework, written for PocketKiln: the GamePad's buttons, touch screen,
gyroscope, microphone and camera map to the phone's, and both screens are shown together.

**PC HTML5 games**: PokéPath TD, from its Linux `.AppImage` (or its Windows install
folder). The game's own HTML5 runs out of its `app.asar` in a web view, with touches turned into a mouse (presses,
drags, hover), its keyboard shortcuts on a small key bar and Back as Escape; its saves are kept in PocketKiln.
Easy as Pi (a Construct 3 game in a small WebView2 program) is added from its `.zip` as downloaded or its unpacked folder,
with an on-screen pad pressing the game's keys.

**PS3 games** (new in 0.21.0, work in progress): inFAMOUS. The PS3's PowerPC code and its SPU programs are recompiled
to native code, and its graphics are drawn on the phone's GPU with OpenGL ES. It plays from the opening into the city,
with sound and saves, and has touch controls of its own. Only the early part of the game has been played so far.
You supply the game's disc folder and its executable in decrypted form (`EBOOT.elf`).

**PS2 games** (new in 0.21.0, work in progress): WWE SmackDown vs. Raw 2007 (PAL), from your own disc image. The main
processor's code and the game's overlays are recompiled, and the graphics are drawn on the GPU. Menus, entrances and
matches run, with sound and saves; entrances are still slow.

**PS Vita games** (work in progress): Dead or Alive Xtreme 3: Venus, from your own copy with its executable in decrypted
form (`eboot.elf`). The ARM code is recompiled and the graphics are drawn with OpenGL ES 3.2, or Vulkan as an option.

**VR games without a headset** (new in 0.22.0, work in progress): The Thrill of the Fight (Steam, your own copy). A stand-in headset gives
the game a head and two gloves, worked out from the touch controls, and shows the picture flat on the screen. Its C#
scripts, compiled as the game runs, are handled by an x86-64 interpreter in the runtime.

**More PC games** (new in 0.21.0, work in progress): Alan Wake's American Nightmare and HuniePop (GOG), Magic & Mayhem
and Virtua Fighter PC (both from their CD images), and the free fan games Power Star Frenzy (Supernova Demo) and
Power Star Frenzy: Star Archives.

**Sunless Sea: Zubmariner** (GOG, new in 0.22.0, work in progress): a 32-bit Unity 5.5 game. Unity's player and Mono are recompiled; the
game's C# scripts, which Mono compiles to x86 while the game plays, are run by the runtime, with the busy parts translated
to ARM64 as they're found (`kiln/runtime/rt_x86jit.inc`). HuniePop's scripts run the same way.

**64-bit Windows games** (new in 0.8.0, first test): NO-SKIN (Steam), a GameMaker game. Its 64-bit
runner is recompiled from x86-64 and runs on a new 64-bit runtime (Win32, Direct3D 11 on GLES 3 with a
shader-model-4 → GLSL ES translator, WASAPI, XInput). The game's own code (`data.win`) still runs in
GameMaker's interpreter at first; from 0.9.0 it's translated to C as well (see below). From 0.10.2 its
Steam achievements unlock on the phone too: a stand-in for GameMaker's Steamworks extension records them.
From 0.11.0 the current Steam version, 1.2.4.0, is supported (with all four achievements); 1.0.2.0 still is too.
From 0.11.1, while you play by touch, the game's controller button prompts show a finger instead, and its
controls screen lists the touch controls (a controller brings the game's own back).

**Unity games** (work in progress, first test): Cats (Steam), a Unity 2022.3 game built with IL2CPP. The exe, Unity's
player (`UnityPlayer.dll`), the game's code (`GameAssembly.dll`) and `baselib.dll` are all recompiled into one library;
the game's data is read from its folder. Windows exceptions (C++ throw/catch, which IL2CPP uses for C# exceptions) run
as they do on Windows, through the game's own unwind information. Steam appears signed in and offline: stats and
achievements are kept on the phone.

## Getting started

1. Install the APK from the Releases page (it's large, about 75 MB, because it carries a
   compiler for the phone).
2. Tap **Add game folder** and pick your game's install folder, for example the Steam
   folder `Sonic Adventure DX` copied to your phone's internal storage. PocketKiln checks
   it's a supported version.
3. Tap **Build game**. PocketKiln turns your copy into native code for your phone, which
   takes several minutes. Keep the app open while it builds. You only do this once per
   game, and again after updates that change how games are built (the app tells you).
4. Tap **Play**.

For iPhone games, switch the platform to **iPhone** at the top of the library, tap **+** and
pick the game's `.ipa`. PocketKiln unpacks it into its own storage, then it builds and plays the
same way.

For Wii U games, switch the platform to **Wii U** and add the folder that holds the game's title
folder (for 3Souls, `000500001017e700`) and its update's (`0005000e1017e700`). Nothing is built:
tap **Play**.

> **Heads-up:** building uses every CPU core for several minutes, so your phone will likely get
> warm or hot and use a fair bit of battery while it builds. That's normal and stops when the
> build finishes. It's best to plug in, leave the phone somewhere it can cool (not under a pillow or in
> a tight case), and not play anything else at the same time. If the phone gets too hot it may slow
> the build down to protect itself.

## Features

- **Touch controls made for the game**: a floating stick wherever your left thumb lands,
  drag on the right to turn the camera, and Jump, Action, Whistle and Pause buttons.
  Controllers work too, and the touch controls hide while one is in use.
- **Touch in menus**: on title screens and menus, tap an item to pick it, swipe to move
  the cursor, tap anywhere else to confirm and two-finger tap to go back.
- **Achievements**: the game's own achievements unlock on the phone, with a pop-up in
  game, a list from the pause menu and the library, and unlock dates. The pictures are
  downloaded once from Steam's public achievements page for the game. (They don't unlock
  on your Steam account.) NO-SKIN's achievements work the same way (1.0.2.0 only has
  the first of its four).
- **Sound**, the intro movie, and black side bars around the 4:3 picture.
- **Performance overlay** and **cheats** per game, from the game's card in the library.
- **Shader cache**: compiled shaders are kept, so they're built once per phone.
- **Performance switches (testing)** per game, all off until you turn them on: skip Flush calls, skip repeated GL
  state calls, streamed vertex data in one buffer, DXT textures to the GPU compressed, medium precision pixel
  shaders, half-size big textures, skip reading pixels back, and help for Mali and other tile-based GPUs. Try them
  one at a time from the game's card and keep the ones that help.

## How it works

1. **Analyse** the game's `.exe`: recursive-descent disassembly plus vtable, callback and
   switch-table discovery finds every function (24,000+ for SADX).
2. **Recompile** each function to C. Registers live in a `KCpu` struct, the 32-bit guest address
   space is one 4 GB host mapping, flags are computed lazily, and every guest call is a C call.
3. **Run** against the runtime, which implements the Windows APIs, Direct3D 9 (on GLES 3, with a
   shader-model-3 → GLSL translator), DirectSound, XInput and DirectInput natively. Games with their
   own stack-switching task systems get host fibers (see `games/*.json` → `hle`).

64-bit games follow the same steps with `src/recomp64.cpp` (x86-64 → C, the game image
identity-mapped at its own address so guest pointers are host pointers) and `runtime64/`. The
differential tester `kiln-fuzz64` runs instructions taken from the game on the real CPU and compares
them with the generated C.

For GameMaker games, `src/gm_native.cpp` also turns the bytecode in `data.win` into C. It finds the
runner's interpreter loop by its code patterns (handler table, VM state layout), then writes one C
function per bytecode blob: instructions in order, branches as gotos, no decoding or dispatch, each
instruction calling the runner's own handler so behaviour is unchanged. A recompiler hook at the
loop's top runs that code and hands back to the interpreter for anything unusual (stack growth,
an unknown blob, a runner it doesn't recognise). Next, common instructions get compiled inline.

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
  src/recomp64.cpp x86-64 (PE32+) -> C translator
  runtime64/       64-bit Win32 / D3D11 / WASAPI / XInput replacement, DXBC -> GLSL ES
  src/gm.cpp       GameMaker data.win reader and bytecode decoder
  src/gm_native.cpp  GameMaker bytecode -> C, run by the recompiled runner
  src/ios_recomp.cpp  iPhone (ARMv6 Mach-O) -> C translator
  tools/           kiln-analyse, kiln-recomp, kiln-ios-recomp
ios/runtime/       the iPhone player (C): guest memory, Objective-C, Foundation, UIKit, GLES 1, OpenAL
app/               Android app (Kotlin + JNI)
games/             per-game configs (identification only)
third_party/zydis  x86 decoder (MIT, git submodule)
```

## Building

GitHub Actions builds the APK on every push (see the **Actions** tab, artifact
`PocketKiln-apk`).

The desktop test runner reads testing switches from `KILN_*` environment variables
(logging, memory dumps, scripted input). They're compiled only into desktop builds,
never into Android ones. To build the host analyser on a PC:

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

`KILN_PERF_FLAGS=<number>` turns on the performance switches in a desktop run (the bits are in
[kiln/runtime/perf_flags.h](kiln/runtime/perf_flags.h)).

## Signing

Official builds are signed with a private release key; local and fork builds use a public
test key. See [docs/signing.md](docs/signing.md).

## Legal

PocketKiln is not affiliated with, endorsed by or connected to SEGA, Valve, Nintendo or any other
game publisher or platform holder. SEGA, Sonic Adventure and Sonic the Hedgehog are
trademarks of SEGA Corporation, Steam is a trademark of Valve Corporation, Wii U is a trademark of Nintendo, and GameMaker is
a trademark of its owner. All
names are used only to identify compatible software.

Code in this repository is MIT licensed. The APK includes mkxp-z (GPL), so the APK as a whole is distributed under the GNU GPL v3; see [NOTICES.md](NOTICES.md), which lists every third-party library with its licence (for example Zydis, MIT, and Apache Commons Compress, Apache-2.0).

## AI use

PocketKiln was built with the help of AI (Anthropic's Claude), directed and tested by
its author on a real phone.

## Starting a game from another app

Launchers and frontends can start an installed game directly:

- Intent action `com.hcode91.pocketkiln.PLAY` with the string extra `game_id` (for example `sadx-steam`), or
- the link `pocketkiln://play/<game id>`, for example `pocketkiln://play/sadx-steam`.

If the game hasn't been added on the phone yet, PocketKiln opens its library and says so.

## Meta Quest games (experimental)

A Quest game is an ordinary Android app that looks for a headset. PocketKiln makes a copy of yours in which it finds a
stand-in one (`vr/`), so the game draws on the phone's screen and is played by **touch**, or with your real hands in front of the
**camera**. Add its original `.apk` under **OUYA / Android / Quest VR**; the copy installs as an app of its own.

- The game's own code isn't changed. Meta's software doesn't exist for phones, and its account library would close the
  game for that reason alone; in the copy, a game that asks Meta is told "Meta isn't available, ownership not confirmed".
  PocketKiln never says a game is owned, so a game that insists on that check won't run.
- Converted games are offline.
- 64-bit OpenXR games that draw with OpenGL ES. Not yet: Vulkan games, and games from before OpenXR.
- ⚙ in the game: touch or camera, how the game is walked, picture size, and moving the buttons about.

## OUYA / 32-bit Android games

The OUYA ran Android 4.1, so its games are ordinary Android apps, but current Android refuses to install apps built
for anything that old, and many no longer start on a modern phone. This part of PocketKiln comes from
[PocketRelic](https://github.com/Hcode91/PocketRelic) and works the same way:

1. Open the platform list and pick **OUYA / Android / Quest VR**.
2. Tap **+** and pick the game's original, complete `.apk`.
3. PocketKiln raises the app's target Android version, applies any known compatibility repairs, optionally adds
   on-screen controls and a cheat menu, and signs it with a key made on your phone.
4. Android installs the converted copy and it gets a tile in the library. Its page has Play and its options (saves,
   logs, OBB data, the beta GameMaker engine).

The ☰ menu's **DISCOVER** browses an OUYA community server. The phone must still run 32-bit apps (for example the Snapdragon 8
Gen 2 in the Galaxy S23); newer 64-bit-only phones can't (the Snapdragon 8 Elite Gen 5 in the Galaxy S26 Ultra), and
PocketKiln says so when you pick a game whose APK has only 32-bit code.

Some of those games play on 64-bit-only phones anyway, without being installed: when the game was made with **Unity 3.5 to 4**,
**ShiVa3D** or GameMaker, PocketKiln offers to keep a copy of its APK and run it itself. The game's own 32-bit engine and scripts are
translated as they run, and PocketKiln answers for Android around them (`relic/engine/src/unity_*.cpp`, `shiva_game.cpp`, `corona_game.cpp`). The game gets touches
and controllers directly; the back gesture opens a small menu. Online services are always offline. Tried so far: Back to Bed and
4-Color Taxi (Unity 4.6), Gridlock, Falling Bird, Beat Drift, Codestorm (Unity 4.3), Asteroid 2012 3D (Unity 4.2), Cube Defender (Unity 3.5), Prince of Persia: The Shadow and the Flame (ShiVa3D), Bloo Kid (Corona SDK). Achievements are kept on the phone. Unity 5 and games built with IL2CPP aren't supported yet. Games'
own purchase checks are always left unchanged. This part is GPL-3.0 (see [NOTICES.md](NOTICES.md)).

## Xbox Live Indie Games (XNA)

Indie games sold on the Xbox 360 were C# programs made with Microsoft's XNA. PocketKiln runs a game's own program on the
.NET runtime (Mono) with an XNA of its own (`kiln/xna` and `kiln/runtimexna`), which reads the Xbox kinds of picture and sound:

1. Open the platform list and pick **Xbox Live Indie Games (XNA)**.
2. Tap **+** and pick the game's Xbox 360 package (one file with a long name and no extension), or the .zip it's in.
3. It's ready to play: nothing is compiled. Saves are ordinary files (Back Up Saves).

Set up so far: The Legend of the Dragonflame High School (XNA 3.1) and Who's Gonna Get The Girl (XNA 4.0, made with
Action Game Maker). `tools/android/build_xna.sh` fetches the runtime and compiles the
XNA; `kiln-run-xna` runs a game on a desktop.

## J2ME (Java phone) games

Old Java phone games (J2ME / MIDP) play on PocketKiln's own J2ME runtime, written for the app
(`app/src/main/java/javax/microedition` and `com/hcode91/pocketkiln/j2me`):

1. Open the platform list and pick **J2ME (Java phones)**.
2. Tap **+** and pick the game's `.jar`. It's recognised by its SHA-1: J2ME games came in a different build for each
   phone (screen size and keys), so each supported game names the build it needs.
3. **Build Game** converts the .jar's Java classes to Android code on the phone (dx), which Android compiles to the
   phone's own machine code. No game files come with the app.

The game's screen is drawn up to 6 times its original size: text and lines at full detail, and its pictures enlarged
with Scale2x/Scale3x pixel-art smoothing (or kept as their original pixels). Saves (record stores) are kept in the app.
`j2me/tests/DesktopHarness.java` runs a .jar on the same runtime on a desktop, with scripted keys and saved frames.
