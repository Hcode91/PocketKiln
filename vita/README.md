# PS Vita games

PocketKiln runs PS Vita games as native Android code: the game's ARM code (its decrypted `eboot.elf`) is recompiled
to C by the same recompiler as the iPhone games (`kiln/src/ios_recomp.cpp` with `kiln/src/vita_elf.inc`), compiled
on the phone, and run on the PS Vita player in `vita/runtime` (`libkilnvita.so`).

## What's here

| Part | Where |
| --- | --- |
| Vita ELF reading: segments, imports (by NID), imported variables, exports, function starts | `kiln/src/vita_elf.inc` |
| NID names (from vitasdk's vita-headers db, MIT) | `vita/runtime/nids.c`, `gen_nids.py` |
| Memory map, loading, imports, guest calls, logging | `vita/runtime/core.c`, `vrt.h` |
| Threads, mutexes, condition variables, semaphores, event flags, events, message pipes, memory blocks, time | `vita/runtime/kernel.c` |
| C library (wide strings, formatting into guest memory), maths, C++ runtime | `vita/runtime/libc.c` |
| Files: `app0:` and save folders, PSARC archives, FIOS2 (with op callbacks) | `vita/runtime/io.c` |
| Pad, touch, motion, display, save data, dialogs, NP and trophies (logged), fibers, ULT, audio ports, NGS, AvPlayer | `vita/runtime/misc.c` |
| GXM on OpenGL ES 3.2 (shaders through Vita3K's recompiler, GPL-2.0-or-later) | `vita/runtime/gxm.cpp` |
| GXM on Vulkan 1.1 (the game page's "Use Vulkan"; `VITA_RENDERER=vulkan`, lavapipe on a desktop) | `vita/runtime/gxm_vk.inc` |
| Phone: EGL on the activity's window, input, JNI | `vita/runtime/platform_android.c`, `VitaGameActivity.kt` |
| Desktop test build (Linux, Mesa) | `vita/runtime/platform_desktop.c`, `vita/host/vita_run.c` |

## Adding a game

Put the game's decrypted executable in its folder as `eboot.elf` (the folder with `eboot.bin`, `sce_sys`, and the
game's data), add the folder in PocketKiln (PS Vita section), and build it. The first build takes a while: the
whole game is compiled on the phone.

## How it runs

- The game sees the Vita's memory at the same addresses (a 4 GB reservation): the executable at 0x81000000, the
  heap, memory blocks, thread stacks, and the runtime's own data.
- Every guest thread is a host thread. The Vita runs a thread woken by a less important one first, on the
  waker's core, and games rely on it (DOAX3's task system re-uses a task the moment it's told it's done). The
  runtime keeps that order: a thread that wakes more important ones waits until they block again, and a woken
  thread that's no more important waits for the wake-up chain to finish (`kernel.c`, all waits bounded).
- LDREX/STREX are a compare-and-swap, so threads that really run at once stay correct.
- GXM draws are recorded and replayed on a render thread that owns the GL context. Render targets are GL
  textures keyed by their address, so a frame never goes back through guest memory.
- Movies (AvPlayer) aren't decoded yet: each one "plays" for an instant and sends the usual events.
- The display queue has a thread of its own (as on the Vita), so the game builds the next frame while the last is
  drawn; vblanks follow a fixed 59.94 Hz clock, and `WaitVblankStartMulti(n)` counts from the thread's previous
  Multi wait (DOAX3 waits 2 a frame: 30 fps).
- Each scene's per-draw data goes up to the GPU in one piece, into a ring buffer guarded by fences.
- Linked shader programs are saved beside the save folder (`shader_cache`, with `glProgramBinary`), so each is
  only translated and compiled the first time it's seen. The game log's `[perf]` line, every 5 seconds, shows
  fps, the render thread's time a frame, and shaders built or loaded.

## Testing on a desktop

Build the runtime and `vita-run` with `vita/host/build_desktop.sh <build folder>`, then:

    vita-run <game.so> <eboot.elf> <game folder> <save folder>

Switches: `VITA_SECONDS=n` (stop after n seconds), `VITA_SHOTS=dir` with `VITA_SHOT_EVERY=n` (save frames),
`VITA_BUTTONS="from-to:mask,..."` and `VITA_TOUCH="from-to:x,y;..."` (scripted input by frame), `VITA_TRACE=1` and
`VITA_TRACE_QUIET=names` (every system call), `VITA_IO_LOG`, `VITA_FMT_LOG`, `VITA_GXM_LOG`, `VITA_GXM_DRAWS`,
`VITA_DUMP_TEX=dir`, `VITA_DUMP_GLSL=dir`, `VITA_SCENE_DUMP=dir`, `VITA_WATCH=addr,...` (log guest words as they
change), `VITA_CRASH_INFO=1` (on a crash, what every thread last waited on).

## Dead or Alive Xtreme 3: Venus (PCSG00771)

Reaches the notices, the logos, the title screen, the main menu and character select on the desktop test build.
Its text is in English: the game picks Japanese for a new save whatever the system language, so the player gives
it a copy of `00/package_data.bin` (its file index) in which the Japanese message files' entries describe the
English ones (`io.c`, `english_index`; `VITA_TEXT_LANG=jpn` keeps the Japanese). Voices stay Japanese.

Not yet: sound (NGS / ATRAC9), movies, the rear touch panel.
