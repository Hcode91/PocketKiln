# Changelog

What changed in each version of PocketKiln. New changes go under **Unreleased** until a release is published.

## Unreleased

- **Old 32-bit Unity games play on phones that only run 64-bit apps** (new, work in progress). Add the game's original `.apk` under OUYA / Android: when Android can't install it, PocketKiln offers to keep a copy and run it itself, engine, scripts, sound, videos and saves. Touch and controllers go straight to the game. First game: **Back to Bed** (Unity 4.6). GameMaker games are offered the same way with the GameMaker engine (beta).
- **4-Color Taxi** (GameStick, Unity 4.6) has touch steering: its TV-box version only took a controller in the levels. Hold the left or right side of the screen to steer; a small pause button shows while driving, and the picture keeps the TV's shape so nothing is cut off.
- Old Unity games played inside PocketKiln have the **Controls** menu (Back, then Controls): your own on-screen buttons, gestures and controller mapping, saved per game.
- **Old 32-bit games made with ShiVa3D play inside PocketKiln too.** First game: **Prince of Persia: The Shadow and the Flame** (GameStick version), with its own swipe controls, sound and saves. Its shop and online score tables are gone and say so.
- **Achievements** for Back to Bed (20) and Prince of Persia: The Shadow and the Flame (30), kept on the phone: in the game's page in the library, and with Back while playing.
- Old Unity games played inside PocketKiln: **Unity 3.5 to 4.3 work too** (they start in another way, and use parts of an old ARM Linux that weren't there). Tried here with Gridlock, Falling Bird, Beat Drift and Codestorm (4.3), Asteroid 2012 3D (4.2) and Cube Defender (3.5).
- **GameStick games** see a GameStick with its own controller, which some of them insist on, whatever controller you use.
- **Touch controls for GameStick games that only knew a controller.** Asteroid 2012 3D: left thumb flies, right thumb fires, pushed up for the engine. Cube Defender: one thumb moves, the other shoots. Gridlock: left thumb moves the guns, right thumb fires. Falling Bird: tap. Other GameStick games get a floating stick and A, B, X, Y. The buttons can be moved or removed in Controls, and all of it goes away while a real controller is connected.
- **Old Corona SDK games play inside PocketKiln** (new, work in progress), without being installed. First: **Bloo Kid** (GameStick). Left thumb walks, right thumb jumps, held for higher; its 17 achievements are kept on the phone. Network, shops and score tables answer as offline.
- **Meta Quest games on a phone, no headset** (new, experimental; one game seen starting on a phone so far). Add the game's own `.apk` under OUYA / Android / Quest VR and choose **Touch** (drag to move and look, tap to touch or click, hold to pick up, with buttons you can move, resize and hide) or **Camera VR (experimental)**, where the front camera follows your real hands. Games walked by pushing off things with the arms get their own controls: the stick, Jump and Climb move the arms for you, and letting go plants both hands, so you stop instead of sliding on. Converted games run offline. OpenXR games only; a game that asks Meta who owns it is told that Meta isn't available and ownership isn't confirmed (never that it's owned), so games that insist on that will still close.
- **Quest games played with bare hands** (new, experimental; Our Space 2.3.1 played through its first puzzle here with its own code, not yet on a phone). Your fingers are the hands: one finger on the cube takes it and carries it, two stretch or shrink it, one finger beside it goes round the small world, two bring it nearer or push it along, and **Menu** opens the game's menu. Carried over a planet, the cube goes to the planet's depth instead of stopping in front of it. Camera VR (experimental) follows your real hands instead. Games that show your own room behind them get a choice of background under ⚙: night sky, day sky, or the back camera.
- **Quest games that draw with Vulkan** (new, experimental; not seen on a phone yet). Tried here with Batman: Arkham Shadow, which loads and draws its main menu scene on its own code; its levels and touch controls made for it are still to do. Nothing about ownership is changed: Meta's side is still answered with "not available".
- **Quest games whose data is beside the APK** (an `obb` folder) ask for that folder when they first start, from the phone or a drive plugged into it, and copy it in. Stopped halfway, it carries on from there.
- The GameMaker engine (beta) stopped at a game's first thread-safe memory operation on ARM phones; those work now.
- OUYA / Android games: a game made only for processors the phone doesn't have (a 32-bit game on a 64-bit-only phone) is turned down when you pick it, with the reason, instead of failing at the very end. When Android refuses an install, the reason stays on screen and goes in the log.
- First piece of Wii U support, not usable in the app yet: a loader for Wii U programs (RPX/RPL) and a recompiler that turns their code into native code, with a tool that checks it against an emulated processor.
- Wii U, still not usable in the app: the console's shaders are translated for the phone's graphics chip, and its drawing library runs on OpenGL ES. The first game tried plays its opening cutscene on a PC.

## 0.22.0

- New game: **Easy as Pi** (itch.io, Windows version), in PC HTML5 games. Nothing to build: add the `.zip` as downloaded, or its unpacked folder. An on-screen pad moves, with Restart and Menu buttons, all of which can be moved and resized (back gesture, Edit on-screen controls).
- PC HTML5 games made with Construct: their saves are copied to the game's save folder, so save backups have them, and importing saves works for PC HTML5 games.
- New game: **Sunless Sea: Zubmariner** (GOG), work in progress. Unity 5.5 with Direct3D 11. Steering buttons for the left thumb, taps for everything else, and the game's own larger UI size from the start.
- **Old Unity games (HuniePop, Sunless Sea): their scripts run many times faster.** The code Mono makes while the game plays is now read once into blocks instead of one instruction at a time, and the busy parts are translated to ARM64 (`rt_x86jit.inc`). Checked against the old interpreter with tens of thousands of random programs, every register, flag and memory byte compared.
- Old Unity games keep their settings (volume, text size, resolution): Unity stores them in the Windows registry, with decimals in a form the runtime didn't know.
- PC games with Direct3D 10 or 11: a picture's smaller sizes are copied to their own places. They went over the picture itself, leaving small copies in its corner, or nothing at all of an icon.
- PC games: a thread that ended through `ExitThread` never counted as finished, so a game waiting for it stopped for good.
- PC games: `movntdq` and a few related instructions are translated.
- New Xbox Live Indie Game: **Who's Gonna Get The Girl**, a comedy choose-your-own-adventure made with Action Game Maker. PocketKiln's XNA now does XNA 4.0 games too: their colours, content files with a game's own kinds of data, fonts, saves, and the Xbox 360's XMA sound.
- PS3 games have their trophies: names, descriptions and pictures from the trophy set in your own copy of the game, a pop-up as each is unlocked, and the list on the game's page and in the pause menu (back gesture). inFAMOUS has 50. The game doesn't need building again.
- The Legend of the Dragonflame High School has ten achievements, after the ones Part 1 has in the game's later collection: the eight story bosses, a hidden fight, and one for the rest. Progress saved before counts.
- New kind of game: **Xbox Live Indie Games** (made with Microsoft's XNA). Their own C# code runs on the .NET runtime in the app with PocketKiln's own XNA; there's nothing to build. First game: **The Legend of the Dragonflame High School** (Ryuuen Koukou Densetsu), added from its Xbox 360 package or the .zip it came in.
- New game: **The Thrill of the Fight** (Steam), a VR boxing game played on the phone without a headset (work in progress). The gloves really travel: jabs, crosses, hooks and uppercuts are buttons, the left thumb walks, a drag looks around, and a tap reaches out and touches that point, menus included. Guard, duck and lean are held.
- PC games made with 64-bit Unity whose scripts are C# compiled as the game runs (Mono) can work now: PocketKiln runs that code itself.
- Building games: a giant function that takes gigabytes to optimise is compiled without optimising, and a file that runs out of memory is tried again on its own, then without optimising, before the build gives up.
- PC games (Direct3D 11): characters bent into shape through stream output are drawn, and what the graphics chip writes isn't read back unless the game asks for it.

## 0.21.0

- inFAMOUS: the touch controls are now see-through glass rings with icons, with gestures: hold Jump to glide, hold Melee in the air for Thunder Drop, flick up for Shockwave, flick down for Thunder Drop, two-finger tap for the radar, two-finger slide for the d-pad powers. The control editor's buttons no longer cover the controls.
- inFAMOUS: touch controls of its own. Buttons say what they do; Aim is a tap on and a tap off; Fire, Drain and Power can be held and dragged to turn the camera with the same thumb; a double tap on the left side is the radar pulse. The controls editor and controllers work as before.
- PS3: far less graphics memory in long sessions: meshes that were drawn once and textures not used for a while are let go. inFAMOUS kept up to 95,000 meshes in over a gigabyte until the phone's driver ran out, which is the likely cause of the huge stretched shapes by the police cars.
- PS3: inFAMOUS saves and loads (its own checkpoints, and Save Game in the pause menu).
- Magic & Mayhem is in the list now (Windows PC, 32-bit): it had been left hidden.
- PS3 (inFAMOUS): the see-through pieces of picture that floated about in front of the sky are gone: they were its heat haze, whose small movements to the left and up were taken for huge ones to the right and down.
- PS3: what the game's helper programs hand to each other and to the graphics is now read in the order it was written on a phone's processor too. That's the likely cause of the huge stretched shapes in inFAMOUS. (PS3 games need a rebuild for all of it.)
- PS3: the camera turns as far as the finger is dragged, however quick the swipe, and slow drags turn it too.
- PS3: the GPU's buffers stay open for writing (where the driver can), instead of being opened and closed for every write: on an Adreno 840 that was half of each of inFAMOUS's frames.
- PS3: fires, smoke and sparks are sent to the GPU the way models are (0.20.0-alpha 842cbab ran inFAMOUS's city at a frame a second on an Adreno 840); the log breaks down where drawing time goes.
- PS3: inFAMOUS looks as it does on the console: the red sky and its light, reflections, surfaces lit from the right side, fires, smoke, sparks and lightning, and in-game video in its own colours. Shadows are drawn in a few dozen draws instead of thousands, and the log says what the graphics thread waits for.
- PS3 (inFAMOUS): **much less work for the phone in every frame.** The game's helper programs (visibility, animation, sound) take well under half the processor time they did: all of their code is recompiled now (five modules and part of the sound engine were missed), and their instructions use the phone's vector unit properly. The main code keeps its registers in the phone's own instead of in memory, and loading a vector takes 9 instructions instead of 38. The graphics thread no longer compares the whole city's vertices and textures with memory every frame. The game needs building again for this one.
- Building: a later change to one part of a player only has the files that use it compiled again, not the whole game. (This update still rebuilds PS3 games in full.)
- New game: Magic & Mayhem (1998), added from its CD image (pick the .ccd or .cue). Its installer is unpacked without Windows, and its films, CD music, saves and quick battles work. Not yet tried on a phone.
- PC games: CDs with an InstallShield 5 installer; 1990s .avi films (Indeo, Cinepak); DirectDraw 4; the CD drive reports the whole disc; message boxes show over full-screen DirectDraw games; those games no longer keep a processor core busy while waiting.
- Fixed: building inFAMOUS on the phone stopped at 21% with "'math.h' file not found".
- PS3 (inFAMOUS): characters no longer have gaps at the knees, elbows and wrists. The game needs building again for this one.
- PS3 (inFAMOUS): textures use the game's own smaller versions at a distance, so walls, rubble and ground no longer turn to speckle; a pink and blue glow down the right edge is gone; more texture formats are read.
- PS3: **inFAMOUS gets past its opening into play**: Cole wakes in the crater and the first control prompt comes up. It
  waited for ever on a black screen because its sound engine runs on a system timer that wasn't there (sys_timer: start,
  stop, connect to an event queue).
- PS3 graphics: a draw's pieces of 256 vertices are joined before they are cut into triangles. Long triangle lists came
  out wrong after the first piece: holes, chequered patches and stray beams across the picture.
- PS3 graphics: **inFAMOUS's glow, lighting, shadows and fog**. The third and fourth drawing targets' address and pitch
  registers were mixed up, so everything that glows (the blast, lamps, screens, lit windows) was lost. New: the depth
  and stencil buffer read back as a picture (the lighting works out positions and materials from it), shadow maps
  compared as the RSX does, the stencil test, and the depth bounds test.
- PS3: inFAMOUS no longer runs out of memory mappings and closes when the city loads. Its thousands of meshes each had graphics buffers of their own (some 32,000, near Android's limit of 65,530 mappings a process); they now share a few big ones.
- The list of platforms scrolls: with ten platforms it had grown taller than the screen, and the last ones (J2ME, OUYA / Android) couldn't be reached.
- A game's sheet (and the other bottom sheets) now ends above the navigation bar: on newer Android the bar covered the last rows, with no way to scroll them into view.
- HuniePop: sound works (the game's sound engine asks DirectSound for its list of outputs in a way the runtime didn't answer, `DirectSoundEnumerateW`, and stayed silent).
- HuniePop: fixed the crash straight after starting on the phone (a kind of memory update Mono does on its own generated code that ARM processors refuse at odd addresses).
- **New, work in progress: HuniePop (GOG), the first old Unity game** (Unity 4, scripts run by Mono). Mono's JIT
  makes x86 code while the game plays, which recompiling ahead of time can't see, so the PC runtime has an x86
  interpreter for code made at run time (`rt_x86interp.cpp`, `"runtime_code"` in a game's config): it runs on the
  same CPU state as the recompiled code, hands faults to the game's vectored handler (Mono's null checks) and follows
  Mono's exception unwinding. With it: threads another thread can really stop, with their registers readable
  (`"stop_threads"`: Mono's garbage collector), DLL thread attach calls (`"dll_thread_calls"`), TLS slots where
  Windows keeps them in the TEB, VirtualQuery that knows a thread's stack, recompiled DLLs in a subfolder of the
  game. On the desktop runner the game reaches its title screen and save menu and takes clicks. Not checked yet:
  the phone, sound, saving, and speed (its scripts are interpreted).
- **PS2, PS3, Vita and Wii U games: the on-screen buttons can be rearranged, and Back opens a pause menu.** These
  players had no menu at all (Back left the game at once). Back now pauses and offers "Edit on-screen controls":
  drag a button to move it, tap one and use Smaller / Bigger to resize it, Reset puts them all back. The layout is
  kept for each game. PS2 and PS3 games also get a d-pad on screen (a small cross above the stick; they had none),
  which the editor moves and resizes as one piece, or takes off ("No d-pad" / "Add d-pad").
- **PS2: sound.** The PS2 player had none. Two parts are in: the PCM that CRI's ADX hands to its IOP driver (movies'
  sound and streamed music: SmackDown vs. Raw 2007's intro movies and menu music), and Sony's SCREAM / 989snd driver
  (sound effects from sound banks), played by OpenGOAL's reimplementation of it (ISC, `third_party/989snd`). Both are
  mixed at 48 kHz for the phone's output. Heard here as a recording: movies, menu music, the menu's cursor sound and
  sounds in an entrance and a match; whether every kind of sound in a match is there (commentary, the entrance
  themes) isn't known yet.
- **PS3: full-screen Bink movies are shown by the player itself** (inFAMOUS's opening movie, at its real speed with
  its sound). The game's own decoder runs as recompiled PPU and SPU code, far too slow for 720p on a phone. When the
  game opens such a movie the player decodes it with FFmpeg's Bink decoders (`libkilnmovie.so`, a library of its
  own) and shows it, holding the game's pictures back until it ends, while the game is handed the movie cut down to
  its first picture and gets on with loading behind it. START or CROSS skips. Small Bink movies (textures in the
  game's world) are left to the game.
- **PS3: recompiled SPU code is only what was found to be code, and all of that is checked against what the SPU
  holds (inFAMOUS stopping after its install check; the game is recompiled again).** The recompiler translated every
  word of an SPU program but only checked the few lines it had reached from the program's start, which for a SPURS
  job, entered through a pointer, was almost nothing. inFAMOUS loads another job over most of one job's place: the
  few checked lines happened to hold the same bytes, the translation of code that was no longer there ran, and a
  fill loop wrote through the whole of the SPU's memory. Code is now also found after returns, through addresses
  the code loads, function tables in the data, switch tables and what lies between pieces of code (from 9% of the
  programs' lines to 95%), words not found to be code are left to the interpreter, and so every translated
  instruction is one that was compared. My desktop test had used a copy of the game recompiled before the job was
  added, which is why it ran there and not on the phone; with the phone's set it stopped the same way, and now runs
  on into the menu's loading with the splash film as fast as before.
- **PS2: the speed line says how many megapixels the draws cover and where the GPU's own time goes** (on
  screen-sized buffers, on small ones, showing, copying; EXT_disjoint_timer_query). SmackDown vs. Raw 2007's
  entrances no longer wait on read-backs, and in their heavy seconds the drawing thread is busy the whole second
  waiting for the GPU: this says for what.
- **PS2: the small depth reads for lights off the screen are answered by the game's thread too, and a buffer is copied
  about once a frame, not at every read.** Most of SmackDown vs. Raw 2007's light checks in an entrance are for
  lights off the screen: their coordinates run past the depth buffer into the colour buffer's pages, which the game's
  thread couldn't answer, so it still waited for the drawing thread 300-700 ms of each second. Each pixel is now
  looked up where it lies in the memory (the depth buffer's copy, the colour buffer's copy with its blocks in their
  own order, or the memory itself), checked against the memory's own addressing for 156,000 random cases. Copies of a
  buffer are taken at most every 25 ms (they were taken up to 70 times a second).
- **PS2: the log says what the phone's Vulkan driver can do** (its name and version, and the extensions a Vulkan
  version of the GS renderer would use to read the pixel it draws over). The first step of that renderer: which way
  it is written depends on the answer.
- **PS3: an SPU's atomic update of a line of memory can no longer wipe out a PPU thread's update there (inFAMOUS
  stopping after its install check on a phone).** The phone's log showed the SPUs' code loaded right, the SPUs running
  off to address 0 in the batch job list, and the main thread waiting on them for good. GETLLAR / PUTLLC and the PPU's
  stwcx. / stdcx. now exclude each other for the line they touch, and PUTLLC writes only the bytes the SPU changed.
  With five SPU threads really running at once the old compare-then-copy could run in the middle of a PPU update and
  lose it; a desktop with two cores hardly ever hit that. Not yet confirmed on the phone.
- **Delphi (VCL) programs: the form that is shown is the active window, and gets the keys.** A VCL program's first
  window is its hidden application window, which is where key presses and the "you are active" messages went;
  GameMaker 8's runner forgets every key each step while its form isn't active. Forms now become active when shown
  and hand that back when they go, as on Windows. Power Star Frenzy: Star Archives takes its keys with this (its
  control setup, title screen and map run on desktop; not listed yet).
- **waveOut plays.** Buffers a program queues with waveOutWrite go through the mixer and come back the way the
  program asked (callback function, event, window or thread message); before, they were only marked done. Creative's
  software OpenAL plays through it (Star Archives' music and sounds). PostThreadMessageA's messages go to the thread
  named, not to whichever thread asks first.
- **PS2: the game's thread no longer waits for the drawing thread at each small depth read, and an unchanged picture
  isn't sent to the window again.** The copy of the depth buffer made the frame before is handed to the game's thread,
  which answers its 4x4-pixel reads itself (SmackDown vs. Raw 2007's entrances had it waiting 500-800 ms of each second
  for the drawing thread to work through its queue). A game that takes several screen refreshes for a frame had the same
  picture sent to the window each refresh: now one in ten of those is. The speed line says what the remaining read-backs
  were for.
- **PS3: the log says where a game stuck.** When a game shows no frame for 10 seconds, each of its threads is listed
  with the system call or import it hasn't come back from; and an SPU that stops on something that isn't code (inFAMOUS
  on a phone, in its batch job list, after the install check) lists its registers, the workload's data and where the
  code it ran was loaded from, against what the memory holds there now.
- **PS2: two things that made the GPU stop and finish its work several times a frame are gone (SmackDown vs. Raw 2007's
  entrances).** The game looks at 4x4 pixels of the depth buffer for each light, to see whether it is hidden: that is
  now answered from a copy of the depth buffer taken without waiting at the same point of the frame before, so a
  light shows or hides one frame late. And it keeps a texture in the memory its crowd figures are drawn in, sending
  again the strips they went over: a transfer that replaces everything a buffer drew in a page no longer has the page
  read back first. The speed line in the log counts both. The pictures of all eleven test recordings are unchanged.
- **Groundwork for Delphi programs (GameMaker 8.1's runner; no game listed yet).** The analyser no longer takes the
  type information, strings and tables that Delphi keeps between its routines for code (Power Star Frenzy: Star
  Archives went from 499 MB of generated C to 43 MB), and the recompiler knows Delphi's ways: try/finally's
  "push address; ret", exception frames and their except blocks, jump tables that follow their jump or are indexed
  backwards, FillChar's jump into a run of stores, and memory copied eight bytes at a time through the x87 (all 64
  bits are kept). In the runtime: about 230 more Windows functions for the VCL (rt_vcl.cpp), window procedures made
  at run time, timers, D3DX 8's maths, and Direct3D 8 on top of the Direct3D 9 renderer (written, not yet run by a
  game). Programs that aren't Delphi's are recompiled exactly as before.
- **PS2: crowds drawn without going back and forth between buffers.** SmackDown vs. Raw 2007 draws every figure
  of an entrance's crowd into a small buffer and then onto the frame, hundreds of times a frame; a phone's GPU
  stores and reloads the whole frame at each change of buffer. The draws onto the frame now wait and are drawn
  together (the small buffer goes on in a copy meanwhile), before anything that reads or writes what they touch,
  so the picture is the same to the pixel. The speed line in a report now also says how many batches the GPU was
  given, how many of them on a screen-sized buffer, and how many draws were kept for later.

- **Power Star Frenzy (v0.2.4 Supernova Demo)**, a free GameMaker: Studio 1.4 fan game, under Windows PC games. Add the
  folder from its zip (the .exe with data.win and the Music folder). Its 32-bit runner is recompiled; on the desktop
  runner it plays from the first screens through the menus into the levels with sound and music, and keeps its settings
  and saves. Touch controls press the game's own keys: d-pad, Jump, Run, Spin jump, Reserve item, Pause, Bubble. New in
  the runtime for it: Direct3D 9Ex (the same device with the Ex methods), DirectSound's device list as OpenAL Soft
  expects it (a device with a GUID, or it plays nothing), and user folders outside the game's folder
  (`user_folders_outside_game`) so GameMaker's runner finds its saves again.

- **PC HTML5 games (Electron): PokéPath TD.** A new section for desktop games written in HTML5 and packaged with
  Electron. Add the folder with PokéPath TD's Linux .AppImage (PocketKiln takes the game's app.asar out of it) or its
  Windows install folder, and it runs as it is in a web view: taps and drags act as the mouse (with hover), Back is
  Escape, a key bar (the keyboard button, top right) has the game's shortcuts, and its saves are kept in PocketKiln
  (Back Up Saves has them).
- **PS2 (groundwork, not in the app yet): a recompiler for the Emotion Engine and a PS2 runtime.** kiln-recomp-ee
  turns a PS2 game's MIPS R5900 code into C (all of it: the multimedia instructions, the FPU, VU0 macro
  instructions), and the new PS2 runtime runs it: the EE kernel (threads, semaphores, interrupt handlers, alarms,
  the game's own system calls), the SIF and an IOP done at a high level (module loading, the disc), the DMA
  controller, the VIFs, a VU0/VU1 interpreter and a software GS. First game: WWE SmackDown vs. Raw 2007 (PAL), which
  boots through its kernel setup and IOP start-up on the desktop and asks for its first files from the disc.
  Code the game loads as it runs (its 22 overlays in BIN.PAC, linked by SN Systems' run-time linker) is recompiled
  too, and the instructions that linker fills in are read from memory as they run. A PS2 section, built from the
  game's disc image, and a PS2 player are in place (the game isn't listed until it shows something).
- **PS3 games (very early): inFAMOUS.** A new PS3 section: add the game's disc folder (PS3_GAME and PS3_DISC.SFB)
  with its decrypted executable saved in it as EBOOT.elf, and PocketKiln recompiles the Cell PPU code to native
  Android code on your phone and runs it on its new PS3 player (PPU threads, LV2 system calls, the system modules,
  SPURS with an SPU interpreter, a software RSX, cellAudio through AAudio, the DualShock 3 on screen or a
  controller). It plays the opening movie (Bink, decoded on the SPU interpreter), shows the loading screen and
  fades in the main menu's Empire City scene; it's very slow (the graphics are drawn in software). The game's disc folder is never written to.
- **Alan Wake's American Nightmare** looked far too dark: the Direct3D 9 layer now applies the game's gamma ramp
  (its brightness), sRGB reads and writes, and float (HDR) render targets.
- **Alan Wake's American Nightmare's psychedelic colours fixed** (black silhouettes, cyan and white blotches, blown-out
  picture): Direct3D 9 vertex shaders can now read textures (they were reading the pixel shader's instead, so the
  characters' ambient light came from the depth buffer), the half-pixel correction moved the picture the wrong way
  (the auto-exposure's 1x1 brightness pass was never drawn, so the exposure ran to its maximum), plus predicated
  instructions, the front/back-face sign, vPos, NaN-free cmp/cnd and sRGB only on 8-bit textures. Then it was far too bright and orange:
  float textures the game fills itself are now kept as float (they were squashed to 8 bits) and UpdateSurface
  (which fills its sky / ambient colour table every frame) does its copy; it now looks like the night it should be.
- **Alan Wake's American Nightmare: a drawing thread.** Its GL calls are recorded on the game thread and played on a
  thread of their own, so the GPU driver's work for one frame overlaps the game's work on the next (on for this game
  only, "render_thread" in its config). The camera drag on the right now moves the mouse (the game turns its camera
  with raw mouse input, which now works), as far as the finger moves, instead of pushing the stick in steps.
- **Alan Wake's American Nightmare: no more flicker on the splash screens and menus with the drawing thread.** A video
  frame's data (it fills a block of the command list of its own) was freed as soon as that block had been played, but
  the upload that reads it sits in the next block, so the next video frame could overwrite it first: half-black
  frames, green bands and smeared titles. Big blocks are now only given back once the whole list has been played.
- **PS3: SPU programs recompiled to native code.** The SPU programs inside a PS3 game's EBOOT (inFAMOUS has eight:
  the Bink movie decoder and its SPURS jobs) are now recompiled to native code with the rest of the game, instead of
  running on the SPU interpreter; the interpreter still runs anything else (and the few instructions that talk to the
  rest of the system). PS3 games need rebuilding once.
- **PS3: SPURS jobs recompiled too.** The SPURS job binaries in the EBOOT (found by their header) and code a game's
  config names (spu_images: inFAMOUS's job manager) are recompiled with the rest, and recompiled code now does the
  SPU's own channels (DMA, events) and runs with interrupts on, so the jobs behind inFAMOUS's title screen no longer
  run on the interpreter (on the desktop: from about 56 to 6 million interpreted instructions a second). Only the
  code in each program is checked against what's loaded (the data among it changes as it runs). Code that still runs
  in the interpreter is named in the log ("SPU code to recompile"). PS3 games need rebuilding once.
- **PS3: the GPU draws the graphics.** A new OpenGL ES renderer replaces the software one: the RSX's vertex and
  fragment programs are translated to GPU shaders, render targets live on the GPU, and textures are decoded once and
  kept until the game changes them. inFAMOUS now gets past the opening movies to the title screen ("Press the Start
  Button" over Empire City). The software renderer is still there if the phone's OpenGL ES can't start.

- **J2ME: add any game as your own.** A .jar that isn't on PocketKiln's list can now be added anyway: pick the screen
  size its build was made for (its manifest's guess comes first). Its settings are kept on your phone only, with the
  games being tried; it never goes on the list. Its on-screen keys are a phone's: the d-pad, 5, 1, 3, 7 and 9, both
  soft keys, star, 0 and hash.
- **J2ME runtime fixes** (found running games on the desktop test harness):
  - A game's files now read as a phone's do: `available()` gives the rest of the file (a stream from the .jar said 0
    or 1, so games that size their buffers by it read nothing and stalled on their loading screens).
  - The media API (javax.microedition.media: Manager, Player, PlayerListener, volume and tone controls), with sound:
    WAV through PocketKiln's own sound output, **MIDI music** (and MP3, AMR) through Android's MediaPlayer and its
    MIDI synthesizer (looping, volume, paused with the app), tone sequences rendered as square waves. Players start,
    end and tell their listeners, as games wait for.
  - List (shown as a form whose buttons are its entries), ChoiceGroup, Gauge and DateField; the SMS API's types
    (sending fails: no network); HttpsConnection, PushRegistry, VideoControl.
  - **Alerts** are shown (as forms: picture, text, their commands as buttons); they go on to the next screen when
    dismissed or timed out. Before, an Alert was never shown, so a game waiting on one (an ad library's "connection
    unavailable: Retry / Exit") stood still.
  - **Soft keys choose a screen's commands** (Canvas.addCommand), as phones showed them over those keys: the right
    one takes Back/Exit/Cancel/Stop, the left the others. Games with commands on their game screen couldn't be
    answered before.
  - Classes with broken local variable tables (left by obfuscators) load: those debug tables are dropped.
  - The desktop harness takes touches (`touch`, `down`, `drag`, `up`), and KILN_J2ME_TRACE=1 lists the files a game asks for.
- **J2ME touch phones' builds**: games made for touch screens get taps on their picture as the phone's own touches
  ("touch" in a J2ME game's config, on for your own games when the build has no keypad or a big screen), and a
  sideways build's Landscape switch starts on ("landscape").

- **PS5 groundwork** (desktop testing only for now; nothing in the app yet):
  - A PS5 game's eboot.bin and .prx modules are recompiled together and run: loaded, linked by NID, given their TLS,
    and started.
  - **Selected functions only** (kiln-recomp64 --only): a huge program (Jumanji's eboot is 373,000 functions) is built
    in steps. Its entry points and everything they call directly get bodies; every other function is a stub that
    names itself when it's reached, and is built in the next step. Files are only rewritten when they change, so a
    step recompiles a handful of files.
  - The first PS5 system functions: mutexes, condition variables, direct and flexible memory (one sparse shared file
    for the console's direct memory), batch maps, time, printf and the C library basics, libc start-up hooks. Error
    numbers are translated to the console's (FreeBSD's).
  - Threads (create, join, detach, exit, attributes, once, thread-specific keys), with the SCE and POSIX names.
  - Files: /app0 is the game's folder (names matched in any case), the console's other folders are kept under the
    save folder; open/read/write/seek/stat/directory listings with FreeBSD's flags and structures. Clocks, sleeps.
  - Apr and Ampr, the PS5's own way of reading files: paths resolved to file ids, command buffers of reads and
    completion signals (written in PocketKiln's own format, since both sides are here) run in order on a worker
    thread. Event queues with user events; reader/writer locks; asynchronous file requests; memory queries.
  - Selected builds also take the eboot's global constructors, and (--siblings) the other functions in the same
    tables of function pointers as a reached one, so fewer steps are needed.
- **More jump tables found** in 64-bit games: a switch's bounds check can be on a register the index was copied from
  (`mov ebx, edi; cmp edi, 5; ja ...; mov eax, ebx`), which left the switch to the runtime and stopped the game when
  it jumped to a case. PC ports are rebuilt once for this (recompiler version 10).
- **SSE4.2 string compares** (pcmpistri, pcmpestri, pcmpistrm, pcmpestrm, and their VEX forms) for 64-bit games. They
  were missing. All four match a real CPU on every immediate value (153,600 cases), flags included. PC ports are
  rebuilt once for this (recompiler version 9).

- **Virtua Fighter PC** (Sega, 1996): added from its CD image. The CD audio music plays, and there's an on-screen pad
  with Guard, Punch, Kick, Start and Options.
  - **Install from a CD image**: the installer button now also takes a CD image (.ccd with its .img, a .cue with one
    .bin, or an .iso). The disc's files are copied out (ISO 9660), and its music tracks go into cdda.bin with a track
    list (cdda.toc), for games that play their music from the CD.
  - **DirectDraw** (1 and 2) for 8-bit (256-colour) games: surfaces, flipping, palettes, colour keys, blits, GDI on
    surfaces, and fullscreen modes. A game turns it on with "gui": {"ddraw": true}.
  - **CD audio through MCI** (cdaudio): play, stop, pause, seek, status, and the notification when a track ends.
  - Also the old _lopen/_lread/OpenFile file calls, and the joystick and wave volume calls the game asks for.
  - Pad buttons can press keyboard keys ("pad_win_keys") for Windows games that only read the keyboard.
  - **Tap the menus**: a tap skips the intro, the logos and the title, and chooses a menu item or a fighter.
    In OPTION, the first tap goes to a setting and a second one changes it. A tap during a fight does nothing.
    This is set up per game ("tap_menus", "tap_skip" in the game's config) for 2D games drawn with DirectDraw:
    PocketKiln finds the highlighted item by its colour on screen and presses the game's own keys to reach the
    one tapped.

- **Mali and Tensor phones** (and PowerVR, MediaTek, Exynos). PocketKiln now tells GPU families apart (`Gpu.kt`), and
  the game log says which one was found:
  - DXVK on Mali and PowerVR: their Vulkan drivers have no BC (DXT) compressed textures and no clip distances
    (Winlator's Vortek layer works around the same gaps). DXVK uses both for nearly every PC game, so the Auto
    renderer picks OpenGL ES there. PocketKiln's OpenGL ES renderers decode those textures themselves (BC1-7). The
    game page explains this, and DXVK can still be chosen by hand.
  - The "Mali / tile-based GPU help" switch is on by default on Mali and PowerVR. The player can turn it off.
  - **BC textures decoded on the GPU** where the OpenGL ES driver takes none (Mali, PowerVR, Xclipse): BC1-5 /
    DXT1-5 go up as an integer texture and one draw decodes them into the texture (`gl_bc_decode.h`), in all three PC
    renderers, instead of the CPU decoding every texel. It gives the same bytes as the CPU decoder. On first use it
    checks itself against the CPU decoder, and a driver that gets it wrong leaves the CPU doing it (logged).
    KILN_BC_GPU=0 turns it off. Uploads under 64x64 stay on the CPU. Ideas from Peanuts Native's Mali fork and
    leegao's Vulkan wrapper, which both decode on the GPU.
  - **Custom Vulkan drivers on any GPU.** The driver section shows on every phone. On Mali it suggests MaliSX2 (the
    ARMSX2 project's Mali driver, in the same .zip format as Turnip). A driver that loads but finds no GPU (a Turnip
    build on a Mali phone) is now dropped for the phone's own, where before it was used anyway. With a driver picked,
    Auto tries DXVK on Mali too, and the game falls back to OpenGL ES if the driver lacks what DXVK needs.
- **16 KB memory pages** (Pixel 8 and later with the 16 KB option, and newer Android 16 phones):
  - PocketKiln's main library and the OUYA engine were 4 KB aligned, so the app couldn't start there. They're now
    built for 16 KB pages, and CI warns about any library in the APK that isn't.
  - 64-bit PC games' VirtualAlloc commits and decommits whole host pages, since 4 KB protections fail on 16 KB pages.
  - The log says the phone's page size.
- PC (desktop runner): KILN_DUMP_SHADERS now also writes the Direct3D 9 and 10 renderers' GLSL, to check against
  the GLSL ES spec with glslangValidator. Strict compilers like Mali's follow the spec where Adreno's lets things
  through.
- Sonic Adventure DX: a **Level select** in the in-game menu (Back), for testing. Pick Sonic, Tails, Knuckles,
  Amy, Big or E-102 Gamma, then any of their stages, bosses, sub-games (Sky Chase, Sand Hill, Twinkle Circuit) or
  an area of Station Square, Mystic Ruins or the Egg Carrier. The game goes there as soon as you're playing (not in a
  menu or cutscene). The stage lists are the game's own Trial lists. It works by setting the game's next level,
  character and mode and asking it to change level, a one-shot memory write that a game's config can set up
  ("level_select"). Every kind was tested on the desktop runner (each character's stages, bosses, the fields, Sky
  Chase, Sand Hill and Twinkle Circuit).
- PC: the switch-table check found no other cut-short switches in Sonic Adventure DX after the issue #4 fix (all
  1,535 checked).
## 0.20.0

- iPhone: **sound in Sonic Spinball** (issue #4) and other games that play OpenAL "static" buffers. Apple's
  `alBufferDataStatic` plays the game's own memory as it changes. Spinball loops a small ring buffer and keeps writing
  the Mega Drive's sound into it just ahead of the play position. OpenAL Soft copies buffers once, so it looped a
  stale copy and was silent. Such a source is now fed live from the game's memory, and its play position is where
  that reading has got to.
- PC recompiler: switch statements in unoptimised code now get all their cases. That code keeps the case number in
  a local variable and compares that (`cmp [ebp-x], n`), not a register. The analyser took an unrelated earlier
  compare as the number of cases and missed the rest, so jumping to one of them stopped the game ("jump to unknown
  guest address"). In Sonic Adventure DX this fixes the crashes meeting Knuckles in Mystic Ruins and entering the
  casino as Tails (issue #4), and other switches like them. Recompiler version 7: built PC games offer an update.
- PC: **controllers in mouse-driven games** (the "point" and "strategy" layouts: Avernum 3, With Authority! and
  others). The sticks move the pointer, the d-pad is the arrow keys and A clicks. The other buttons do what each game's
  `gamepad` config says (by default B right-clicks and Start is Esc). Anything can still be changed in the controls
  menu's controller mapping. Avernum 3: B Talk, X Mage, Y Priest, LB Look, RB Get, LT Wait, RT Fight/Fire, Start
  File, Select Menu (issue #3, for the Retroid Pocket's built-in controller).
- PC: a quick tap is no longer lost on a still screen in windowed (GDI) games such as Avernum 3 and WWF With
  Authority!. Button presses waited for the game's next frames, and these games draw only when something changes;
  now a short time counts as well. With Authority! played through a full Play Computer match (X-Pac, pin, result
  screen, back to the menu) with both entrance videos.
- New PC game: **WWF With Authority!** (2001, Genetic Anomalies / THQ), played offline: Learn to Play, Play
  Computer and the missions. Install it from its installer (WWF-With-Authority_Win_EN.exe), then its update when
  asked (WWF-With-Authority_Patch_Win_EN.exe).
  - Installers: "Install from a game installer" now also reads InstallShield 3 setup files (games from around
    2000), with a game's update applied over it. The update's cut-down entrance videos don't replace the full ones.
  - Entrance videos play: an MCI video window given an MPEG-1 file decodes it (pl_mpeg), draws it into the window
    and mixes its sound into the game's audio. Other video files still finish at once.
  - Starts offline at once: a game config's `host_aliases` can name a dead server with "" so it isn't looked up
    (the game's old server names now point at parked web servers, which it waited on for about 20 seconds).
- PC: WWF With Authority! gets **into a match** (the first Learn to Play tutorial, The Rock against Triple H). Fixes:
  - lstrlenA, lstrcpyA, lstrcatA, lstrcmpA/lstrcmpiA and lstrcpynA take strings of any length (they stopped at 4096
    characters, which cut the game's 10 KB card and tutorial scripts short: "Mismatched open parenthesis").
  - wsprintfA/wvsprintfA: a %s is no longer cut at 255 characters; the whole output stops at 1024, as on Windows.
  - For windowed games, mciSendCommandA opens devices and every clip "finishes" at once (MM_MCINOTIFY to a
    caller that asks), and MCIWndCreateA makes a real (black) video window that reports its device and mode; it
    is a cdecl function (the caller takes its arguments off the stack). Entrance videos are not shown yet.
- PC: **WWF With Authority! starts and plays offline** on the desktop runner: the "can't reach the server, play
  offline?" prompt, making a manager and the offline introduction. Fixes found on the way, for every game:
  - Winsock: wsock32.dll's functions 10-12 are inet_addr, inet_ntoa and ioctlsocket (ws2_32 numbers them 11, 12,
    10). Since the Cube World fix both DLLs used ws2_32's numbers, so a wsock32 game calling ioctlsocket got
    inet_ntoa, which takes fewer arguments: its stack and saved registers were thrown off.
  - Windows with WS_CLIPCHILDREN no longer draw over their child windows (a parent erasing its background wiped the
    whole game screen).
  - Edit boxes take typed text (focus on a click, characters and backspace, length limits, password stars, a caret,
    EN_CHANGE) without each typed letter arriving twice; rich text (RTF) put in an edit box shows as wrapped,
    scrollable plain text, as the RichEdit box it stands in for would.
  - Pattern brushes made with CreateBrushIndirect (BS_PATTERN, BS_DIBPATTERNPT).
- J2ME: **WWE Hardcore (THQ Wireless, the Nokia 176x208 build) runs**, with touch buttons for its keys (punch,
  kick, two specials, block/pin, soft keys, sound). New in the J2ME runtime for it: Nokia's FullCanvas and Sound
  (tones, Smart Messaging ringtones as square waves, WAV), forms with text boxes (shown as a dialog with the
  phone's keyboard, for name entry), and javax.microedition.io (no network: a connection fails as on a phone without
  one). Games that read their files with "".getClass().getResourceAsStream(...) now find them: those calls are
  redirected to the game's .jar when its classes are converted (ClassPatch).
- PC: more of Windows for WWF With Authority! (still being brought up): polygon regions, FillRgn, FrameRgn,
  GetClipRgn, MaskBlt, LoadBitmapA from the program's resources, GetTextExtentExPointA, GetTabbedTextExtentA,
  GetTextAlign, IsChild, Get/SetWindowPlacement, lstrcpynA, lstrcmpA, CharLowerA, wvsprintfA, mmio (reading WAV
  files chunk by chunk), and stand-ins for menus, palettes and a few shell calls.
- iPhone: **Blades of Fury runs** (Gameloft, 2009, ARMv6; it never came to Android, only iPhone and bada) to its
  menus, name entry and tutorial. It needed more of GNU libstdc++ (the C++ library of the iOS 3 SDK): wide strings
  (std::wstring, 4-byte characters), more std::string functions, and string streams (stringstream, ostringstream,
  istringstream for char and wchar_t) built the way the game's inlined code expects: the library's vtables, VTTs
  and construction vtables are laid out as GCC lays them out (tools/ios/gen_gnu_vtables.py writes them from a
  model of the classes), and number output (dec/hex/oct, width, fill) and word input go through the stream
  buffer. Also read-write locks, AudioFileReadBytes, NSString stringWithContentsOfFile:, NSData
  initWithContentsOfURL:, and no music library for MPMediaQuery.
- iPhone: views are laid out after the app's launch method returns, as UIKit does, not the moment they're added
  (Blades of Fury's view needs the game set up first).
- iPhone: a fired or invalidated NSTimer can no longer stop the timer that took its slot (a game invalidating an
  old one-shot timer could cancel the "movie finished" one and wait forever).
- iPhone: with no sound device (the desktop test runner), OpenAL hands the game a silent stand-in device instead
  of failing, as a game may ask again and again.
- iPhone: **Crash Bandicoot Nitro Kart 2 and Brothers in Arms: Hour of Heroes run** (both 2008-10, ARMv6; neither
  ever came to Android). Crash plays sideways like on the iPhone (it turns its own picture without saying so in its
  Info.plist, so the runtime keeps a short list of such games) and steers by tilt. Brothers in Arms saves where the
  iPhone kept its Documents folder (beside the .app), which now leads to the game's own documents folder. Also new
  for them: environment variables the game sets for itself (setenv/getenv), -[NSString getCString:],
  isAbsolutePath and writeToFile:atomically:(encoding:error:), -[NSURL initFileURLWithPath:], +[NSData
  dataWithContentsOfURL:] for files, glMaterialx/xv, glTexEnvxv, CGImageCreateWithMask, atexit, rewind and a few
  more.

- PC: **host a Cube World server on the phone.** Cube World's page has a Server section: "Build the server" once (it
  builds Server.exe from the game folder, like the game), then "Start the server" runs it in the background with a
  notification (Stop is on it). Play the game and Connect to Server with 127.0.0.1; friends on the same Wi-Fi use the
  phone's Wi-Fi address (shown on the page and in the notification). For friends anywhere else, a private network app
  such as Tailscale or ZeroTier on both sides gives the phone an address they can reach; mobile data alone can't be
  reached. Friends on a PC can join with the Windows Cube World alpha. Any game's config can name its own server
  ("server": its exe and DLLs).

- iPhone: **NEON-heavy games load and run faster** (recompiler version 7: iPhone games are offered Update). The most
  common NEON instructions (loads and stores of whole registers; integer add, subtract, multiply and
  multiply-accumulate; float add, subtract, multiply and multiply-accumulate; bit operations; shifts by an
  immediate or a register; duplicating a core register) are written into the game's code with their registers
  fixed, instead of a call that decodes the instruction every time it runs. Gangstar Vegas runs about 1.5 billion
  NEON instructions while it loads; 9 in 10 of them now skip the decoding, its hot loop runs about 5 times faster,
  and on the desktop test runner it reaches its menu in 16 s instead of 26-34 s. Checked against the old path on
  4,300 random instructions, including NaN and denormal floats.

- **Upscaling for iPhone and J2ME games**, in each game's Graphics settings:
  - iPhone: **Texture upscaling** (Off / 2x / 3x / 4x): the game's pictures are enlarged with xBRZ as it loads them,
    so edges and curves stay smooth. **Render resolution** (Original / 2x / 3x / 4x) for games made for OpenGL ES 2
    (Gangstar Vegas, for one): the 3D is drawn at that many times the iPhone's resolution, then fitted to the screen.
    The game itself still sees an iPhone's screen.
  - J2ME: the **Upscaling filter** replaces the Smooth switch: Off (original pixels), Scale2x / Scale3x, xBRZ, HQx or
    Smooth (bilinear). A game that had Smooth off keeps Off.
  - xBRZ (GPL-3.0) and hqx (LGPL-2.1) are in third_party, listed in NOTICES.md.

- PC: **Cube World (Alpha)** (recompiler version 6: PC games are offered Update). Picroma's 2013 alpha: add the
  whole game folder. It plays from the title screen through making a character and a world into the game, with
  sound, on the desktop test runner. Touch controls follow the game's own: the stick moves, a drag turns the camera,
  a tap attacks, press and hold for the special attack, Attack / Special / Dodge / Jump buttons, and More for
  abilities 1-4, items, interact, light, pet, walk, climb, skills, crafting, inventory, map, chat and zoom. In menus
  a tap clicks where you tap; the keyboard button types character and world names. Added along the way:
  - PC recompiler: **much smaller builds for some games** (Cube World: 130 MB of C instead of 543 MB, so its build no
    longer sits on one part for ages). Things that aren't functions are no longer taken as functions, each compiled
    with a copy of whatever code follows: the cases of a big switch when its function hadn't been walked yet (87
    copies of a 90 KB function in Cube World); numbers in data that merely look like code addresses, in a game with
    relocations; and tables and text that Microsoft's DLLs keep among their code (export names, exception tables,
    error messages).
  - A windowed game whose back buffer has another shape than its window (Cube World: 800x600 and 1920x1080) gets a
    window the back buffer's size, so it fills the screen instead of drawing 4:3 in the middle.
  - The keyboard button follows keyboards that build up a word before committing it (Samsung's, Gboard): each
    letter goes to the game as it's typed, with Backspace for any the keyboard takes back. The log notes what the
    keyboard sent and the first characters the game was given.
  - TranslateMessage turns a typing key's WM_KEYDOWN into WM_CHAR (US layout), so the keyboard button types into
    games' text boxes (Cube World's character and world names); text from the phone's keyboard arrives as WM_CHAR.
  - Multiplayer: **Connect to Server** works (Cube World's config turns on real ws2_32 sockets). Tested on the desktop
    with the game's own Server.exe, recompiled, at 127.0.0.1: "Player 0 joined" and the game plays on the server's world.
  - Winsock: ordinals 10-12 were mixed up (10 is ioctlsocket, 11 inet_addr, 12 inet_ntoa), so a game importing
    inet_addr by ordinal (Cube World) got inet_ntoa and connected to a nonsense address.
  - `menus_by_recentring` in a game's config: the pointer stops being put back in the middle means a menu is up.
  - XAudio2 (2.7) sound: the engine, source/submix/mastering voices and their callbacks.
  - GLU polygon tessellation (gluNewTess and friends, using libtess2), which Cube World uses for its title lettering;
    a triangle with a corner the tessellator couldn't place is left out instead of drawn as a long spike.
  - ReadFile/WriteFile honour an OVERLAPPED offset, so SQLite databases read correctly (Cube World keeps its
    pictures in them).
  - A save file that doesn't exist yet is copied from the game's own copy before the game writes to it, instead of
    starting empty.
  - The recompiler finds `__except` blocks from SEH scope tables, so an exception caught by one carries on there.
  - Windows 7 processor topology, thread-pool waits and timers, timer queues, atoms and other kernel32 calls the
    Visual C++ 2012 runtime needs; GetAdaptersInfo, CommandLineToArgvW and event-trace stubs.

- iPhone: **atomic instructions are really atomic** (recompiler version 6: iPhone games are offered Update). An
  iPhone game's threads run at the same time on the phone, but LDREX/STREX were a plain load and a store that
  always succeeded, and SWP a plain swap, so two threads could both take a lock or lose a reference count. Gangstar
  Vegas crashed on the phone with "a pure virtual C++ function was called" (an object freed while another thread
  still used it). LDREX/STREX are now a compare-and-swap with a per-thread exclusive monitor (as the PS Vita runtime
  already did) and SWP an atomic exchange.

- iPhone: **Gangstar Vegas crashing in its opening cutscene** ("call to 00000000/00000248, not the start of a
  function"). An NSEnumerator's dealloc read its own address after releasing its array, by which time that had been
  overwritten, so it freed the array a second time; the memory went on to hold other objects that were then freed
  under the game. The same mistake is fixed in -[NSString dataUsingEncoding:] and -[UILabel setText:]. A string
  released again after its dealloc is no longer quarantined (and freed) twice. `PPN_WATCH=<address>` logs what happens
  to one heap block or object (allocations, retains, releases, frees) for tracking such things down.

- iPhone: **Asphalt 4's black screen on the phone, the real cause**. It makes its OpenGL context current on its drawing
  thread before giving that context the window, so the thread got a windowless context of its own and everything was
  drawn off-screen. When the window's storage is given to a context that is current on another thread, that thread
  now takes the window's context over (as when the order is the other way round). A surface change is also only
  handled by the thread that has the context (another thread doing it left the drawing thread with none).
- iPhone: **Asphalt 4's render target on Adreno**. Its 512x512 render target is an unsized GL_RGB texture, which
  Adreno's OpenGL ES 1 driver won't draw into (every clear and draw failed with 0x506). When a texture attached to a
  framebuffer leaves it incomplete, the texture is made again as RGBA8 (then RGB565) until the framebuffer is
  complete; a 24-bit depth renderbuffer the driver won't pair falls back to 16-bit the same way.
- iPhone: **Gangstar Vegas's 3D scene had no depth buffer**. OpenGL ES 2 games are now told about
  GL_OES_depth_texture (Gangstar Vegas only attaches a depth buffer to its scene framebuffer when it is there), and
  unsized depth textures become the sized formats OpenGL ES 3 asks for. Found by Antigravity. `PPN_GL_TRACE` also
  logs framebuffer and renderbuffer setup for OpenGL ES 2 games.

- iPhone: **sound for Asphalt 4**, and for games that play through audio queues and audio files. Audio queues
  really play now (each on an OpenAL source of its own, buffers handed back to the game as on iOS): linear PCM,
  Apple Lossless (Apple's open-source decoder, `third_party/alac`) and AAC (the phone's decoder). AudioFileStream
  parses WAV and MPEG-4 audio (.m4a) into packets, and AudioFile opens, describes and reads them (Asphalt 4's sound
  effects come through the first, its music, Apple Lossless .m4a, through the second). OpenAL: alGetError with no
  current context says no error, as iOS does (Asphalt 4 gave up on sound otherwise).
- iPhone (OpenGL ES 1): framebuffers other than the window's are real ones (render to texture), with real
  renderbuffers, and the game's own viewport while one is bound. Asphalt 4 attaches a texture to one, which the
  phone's driver refused when every framebuffer was the window: a black screen. glTexImage2D errors now say what
  it was given.
- iPhone: **Asphalt 4: Elite Racing** (Gameloft, 2009, version 1.3.8), new: menus and races run on the desktop (no
  sound yet). The recompiler now finds C++ static constructors kept in __TEXT,__StaticInit (it missed 2,400 of the
  game's functions, and the game crashed at start); libstdc++'s atomic counters and string _Rep::_M_destroy;
  AudioFileStream and AudioQueueFreeBuffer stand-ins. iPhone builds from before offer a rebuild (recompiler 5).
## 0.19.0

- PC: **Avernum 3** (GOG, the original 2002 game), new: playable on the desktop from the title screen through party
  creation into Fort Emergence, with saving and loading. It's the first game that draws with Windows GDI in ordinary
  windows and dialog boxes, so PocketKiln now has its own (a game's config "gui"): windows and dialog boxes from the
  game's templates (push buttons, static text and scroll bars that work), GDI drawing (DIB sections, monochrome masks,
  any raster operation, lines, regions) and text in Arimo (the same widths as Arial); PlaySound; the window menu as a
  list (Menu button); and the open/save boxes as a list of the saved games. New touch layout "point": a finger is the
  mouse, with a column of the game's keys (File, Look, Get, Talk, Wait, Mage, Priest, and Keys for the rest).
- PC: resources named "#123" (Avernum 3's sounds) are found; FreeResource.
- The Guild 2: dragging one finger now moves the camera anywhere on the map (the game's W A S D camera keys, held
  in the direction of the drag). It used to hold the right button and move the pointer, which stopped at the edge of
  the screen.
- PC (DirectSound): a game can lock the primary buffer (Avernum 3 does).
- PC: games load a little faster from the phone's storage: a file opened for reading is looked up once and opened
  straight away (two fewer checks of the shared storage per file), and each function a game looks up is logged once
  (The Guild 2 looked up the same two thousands of times while loading).
- The Guild 2: the camera no longer scrolls on by itself after a drag ends near the screen's edge (the game's edge
  scrolling is turned off; drag to pan instead).
- PC (Direct3D 9): fixed-function lighting now works for vertices without normals, using the material's emissive
  and ambient colours (and vertex-colour material sources). Gamebryo games drew their dropdowns, list boxes, panels
  and portraits as plain white boxes before. The Guild 2 is now in-game on the desktop with its HUD drawing right.
- PC (Direct3D 9): Direct3D calls made from a game's second thread (loading screens) get a shared GL context.
- PC: **The Guild 2: Renaissance** (GOG, version 4.21), work in progress: on the desktop it reaches the main menu
  (the animated town behind it, its music), the world settings and character creation. Its touch layout is new
  ("strategy"): tap to click, drag to pan the camera, press and hold to right-click (inspect), pinch and twist to zoom
  and rotate, two fingers up or down to tilt; a column of buttons (Esc, Pause, game speed, Map) and "Keys" for the
  rest (Dynasty, Diary, Politics, Buildings, quick save and load ...)
- Games that use FMOD 3 (the FSOUND API) play their sound through PocketKiln's own replacement instead of the game's
  fmod.dll: Ogg, WAV (PCM, IMA ADPCM, MP3 inside) and MP3, samples and streams, 3D positions. (The Guild 2's
  fmod.dll is packed, and its mixer wrote over the game's memory when recompiled)
- DirectSound: IDirectSoundBuffer::GetCaps gives the buffer's size (it left the answer unset). DirectInput: the
  number pad, Pause and Print Screen keys

- PC games (groundwork for The Guild 2: Renaissance, not playable yet): switch tables with more than 256 cases, and
  callbacks that are short routines with no usual opening, are recompiled (the recompiler version goes up, so 32-bit PC
  games recompile once). A game's config can say a module stands in for another DLL ("module_aliases", e.g. FMOD's
  calls to the system C runtime going to the game's own msvcr71.dll). Windows: DefWindowProcA lets windows be created
  and closes the window it's given (not always the main one); a splash window made by another thread keeps its own
  window procedure and gets its messages on its own thread; each new main window is activated; volume textures'
  levels (IDirect3DVolume9) can be locked; more small Windows functions (key names, VkKeyScanA, dialog items, Winsock 2
  events, PIX markers)

- **Older GOG installers** install too: the 2013-2016 style, where the setup .exe is only a front end and the whole
  game is a RAR archive in the .bin parts beside it (for example The Guild 2: Renaissance 2.2.0.5). PocketKiln reads
  the archive (libarchive 3.8.11's RAR reader), unpacks its game folder and checks every file; a damaged .bin says which file
  failed. Before, these installers unpacked only a small helper DLL and found no game

- iPhone: **N.O.V.A. Near Orbit Vanguard Alliance** (Gameloft, 2010, version 1.2.8). Runs on the desktop through the
  title screen, menus and the opening cut-scene. What it needed:
  - the recompiler finds the routines of games shipped without any symbols (no list of function starts): routines whose
    addresses are stored in the game's data or loaded in its code, ARM switch helpers recognised by their code, and
    jump tables whose size is loaded from a literal pool
  - the runtime has the parts of the GNU C++ library that games built with the iPhone OS 3 SDK call (strings, string
    streams, lists, maps and sets, dynamic_cast)
  - a game that draws from a thread of its own (Gameloft's do) takes the OpenGL context over to that thread; presents
    wait for the next 60 Hz tick on the desktop as on the phone
  - an ARMv6-only game runs as on an iPhone 3G, without OpenGL ES 2, so games with both renderers use their ES 1 one
  - movies (MPMoviePlayerController) are skipped: the game is told each one finished
  - also AppleLanguages in the defaults, sizeWithFont:, initWithCString:, OpenAL buffer queues, CFNumberGetValue,
    CGAffineTransformConcat and a few more calls

- 32-bit PC games: the **DXVK renderer** too, for games drawing with Direct3D 9 (DXVK's Direct3D 9 on Vulkan). The game's
  page has the same GRAPHICS section (Renderer, Vulkan driver) as 64-bit games. A 32-bit game can't use DXVK's objects
  directly, so each Direct3D 9 call is carried across: its 32-bit arguments, the structures with pointers in them, and
  its objects; locked buffers and textures are copies in the game's memory. The adapter's identity, display modes and
  capabilities stay PocketKiln's, so saved settings stay valid. Tested on the desktop with GTR2: menus, the car preview,
  and driving at Imola. Taps map onto the picture correctly with DXVK (they used the OpenGL ES surface's size)

- 64-bit PC games: a **DXVK renderer** (DXVK 3.2.1, Direct3D 11 on Vulkan) beside the OpenGL ES one. Each PC game's
  page has a GRAPHICS section: Renderer Auto / OpenGL ES / DXVK, where Auto takes the game's own setting (DXVK for
  demanding games, OpenGL ES otherwise). DXVK needs a recent Vulkan driver (Vulkan 1.3); if the phone's own driver
  can't run it, the game starts on OpenGL ES and the log says why. "Add a Vulkan driver (.zip or .so)" installs a
  custom driver, and each game's page picks its **Vulkan driver**: the phone's own, or any driver added. Several drivers
  can be kept: Turnip builds (such as PocketTurnip) and Qualcomm's own Adreno drivers, as a bare .so or in the driver
  package format emulators use (.zip with meta.json). They're loaded under Android's Vulkan loader with libadrenotools,
  as in emulators. The game's log says which driver loaded (GPU, Vulkan version) and includes DXVK's own warnings and
  errors, so a driver DXVK can't use says what it lacks. DXVK's shader cache is kept in the game's folder. Tested with
  Plants vs. Zombies: Replanted

## 0.18.0

- PS Vita games: **downloadable content**. Add DLC (.zip) on the game's page installs the decrypted DLC folders
  (00DLC…, each with its sce_sys) for that game; the game sees them as addcont0: and they're listed there with a
  Remove button. First use: Dead or Alive Xtreme 3's swimsuit DLC
- 64-bit PC games: Direct3D 11 vertex shaders get SV_VertexID and SV_InstanceID from the GPU's own counters. Unity's
  final copy of each frame to the screen draws a triangle from the vertex number alone, and it drew nothing before, so
  **Plants vs. Zombies: Replanted** stayed on "Loading…" while the level ran behind it. It now plays. Also for PvZ:
  thread names and per-thread CPU time in the "Stuck?" report, typing into the game (⌨), the Steam calls it makes,
  BC6H/BC7 textures, and much faster streaming of Unity's vertex data
- 64-bit PC games: Unity 6 support work for **Plants vs. Zombies: Replanted**. Shadow-stack instructions (in Unity 6's
  setjmp) now do nothing, as on a PC without shadow stacks, instead of stopping the game; WaitOnAddress /
  WakeByAddress (so Unity's threads sleep instead of spinning) and InitOnceBeginInitialize / InitOnceComplete are
  implemented. PC games offer **Update**: only the recompiled files that changed are compiled again
- New platform: **J2ME (Java phones)**, on PocketKiln's own J2ME runtime. A game's .jar is converted to Android code
  on the phone and drawn up to 6 times bigger, with sharp text and pixel-art smoothing for its pictures (Smooth
  graphics on its page). First game: **God of War: Betrayal** (the 132x176 build, version 1.4.68), with touch
  controls (d-pad, Attack, Jump, Block, Weapon, Power Up, Menu) and controller support. J2ME games play upright,
  their screen across the top and the controls below, or sideways with the Landscape switch
- PC games: **control profiles**. Each game can have several, switched from its page or in the game (Back → Controls),
  and exported or imported as a file. A profile can add your own on-screen buttons (drag to move, tap to change), remap
  any controller button, trigger, stick direction or keyboard key, and bind two- and three-finger taps, two-finger
  swipes and pinches. Anything can do a controller button, a key, a mouse button or wheel, or a tap, two-finger tap,
  hold, swipe or pinch at a spot you pick. The game's own touch layout can stay, be faded or be hidden
- PC games: a physical keyboard now reaches the game as a PC keyboard
- iPhone: **Sonic Spinball** plays (try it from its .ipa): games drawn with UIKit views and images, touches reaching
  a view's controller (Spinball's on-screen pad and menus), its New Game, and fat .ipa programs with a 64-bit part.
  iPhone games offer **Update** once
- The PC recompiler and the ARM one (iPhone and Vita games) now have version numbers of their own, so a change to one
  only offers **Update** to the games it builds
- New: **OUYA and other old 32-bit Android games**, brought over from PocketRelic, as a platform of the library:
  pick **OUYA / Android (32-bit)** in the platform list, tap **+** and choose the game's original `.apk`. PocketKiln
  converts it (newer target Android version, known compatibility repairs, optional on-screen controls and cheat menu)
  on the build screen, signs it and Android installs the converted copy, which then has a tile like any other game.
  A game's page has Play, save backup and restore, OBB data, logs, the beta **GameMaker engine** and uninstalling.
  The ☰ menu has the **DISCOVER** OUYA store, the Shizuku virtual controller test and the global game log. The store
  works over HTTPS only (its plain-http links are upgraded); PocketKiln allows no plain-http connections at all. There's no **Export APK**. The phone must still run 32-bit apps (the Galaxy S23 does). A game
  already converted by PocketRelic must be uninstalled before PocketKiln converts it (each app signs games with its
  own key)
- New (work in progress): **PS Vita games** — a PS Vita player (`vita/runtime`, `libkilnvita.so`) and the Vita's
  ARM code recompiled to native code on the phone (`kiln-ios-recomp --vita`). First game: **Dead or Alive Xtreme 3:
  Venus** (PCSG00771), which reaches its title screen and main menu. GXM graphics on OpenGL ES 3.2 through Vita3K's
  shader recompiler and SPIRV-Cross; FIOS2 and PSARC archives; threads with the Vita's wake-up order; on-screen
  Vita controls (with the PlayStation symbols), controllers, and the touch screen on the picture. Movies are skipped
  and there's no sound yet. See `vita/README.md`
- New: **Vulkan for PS Vita games** — a second renderer beside OpenGL ES (`vita/runtime/gxm_vk.inc`), switched on
  per game with "Use Vulkan" on the game page. Each GXM scene is one render pass, the draw data goes in one ring per
  frame, uniforms in uniform buffers, pipelines built on a worker thread and kept in a pipeline cache file.
- New: **shaders built before a Vita game draws** — every shader combination used is written to a list beside the
  shader cache, and the catalogue can ship one (`games/<id>.shaders.txt`: hashes and draw settings only). At start
  the list is built first, behind a progress bar; the programs come from the game's own eboot, files and archives.
- New: **texture mods for Vita games** (the game page's Texture Mods) — Extract saves a game's textures as PNGs
  (`<game folder>/kiln_mods/textures`, read from its .tmc / _TMCL.tmcl models, loose or in its archives); Build
  Texture Mod puts every changed PNG back in its own format (BC1/BC2/BC3/RGBA, swizzled, all mip levels) in a copy
  of its file the same size (`kiln_mods/files`), which the player reads in place of the game's.
  Screens' pictures too (`.kslt` texture lists, the English ones the player shows).
- GTR 2: car and track mods, added in the Mods section on its page. Mods that come as a Teams or Locations folder
  (or another of GameData's) on their own are put inside GameData. A .rar has to be unpacked first, then its folder
  added
- King of Retail: shaders with more textures than GLES allows one stage (16 on Adreno) are kept to 16 instead of
  failing to link and being skipped (a texture read through two samplers keeps the first one's filtering; past 16,
  the last few share one). Texture units go to the pixel shader first. This was the likely cause of the black
  scene with no models
- King of Retail: the standard touch layout (stick, tap to click there, hold to right-click, buttons for its real
  keys: Use E, Edit Q, Rotate Space, Cancel Delete, and in More: turn, camera, UI, speed, wheel rotate, mirror)
- King of Retail: the 3D scene (including behind the menus) was black: Unreal draws its colour grading table, which
  every 3D pixel goes through, into a volume texture with a geometry shader, which wasn't run, so the table stayed
  black. Win64 games now draw such geometry-shader instances one slice at a time (the pixel shader is told the
  slice), and log when they do; compute shader dispatches are logged as skipped
- Win64: the game's save folder is created when it starts. It didn't exist, so every folder and file a game made
  failed (King of Retail: its settings, and the manager save, so "Select manager" stayed empty)
- Win64 (Direct3D 11): compute shaders run (GLES 3.2 compute): thread groups and their IDs, texture UAVs as images
  (RGBA32F/16F, RGBA8, R32 and their integer forms), raw / structured / typed buffer UAVs as storage buffers,
  shared memory, barriers and atomics; ClearUnorderedAccessView. Buffers a compute shader writes are read back so
  the rest of the renderer sees the results. King of Retail's automatic exposure (the overbright picture) and
  other passes that used them were skipped before
- Win64: the log lists what happens to files in save folders (writes, renames, deletes, folder searches), to find
  why King of Retail's new manager doesn't appear in "Select manager"
- Win64: after a resolution change (Unreal then draws from another thread, on a shared GL context) every draw failed
  (GL error 0x506): framebuffers are now made per GL context, and the GL state cache is reset when drawing moves
  to another context
- King of Retail (and any "fps" layout game whose config lists a "keyboard" key): a keyboard button left of Esc
  opens the phone's keyboard for typing names; each character goes to the game as its key, Done presses Enter
- Unreal Engine 4 games (Win64): the keyboard reaches the game as window messages (WM_KEYDOWN / WM_KEYUP /
  WM_CHAR), MapVirtualKey answers, and the mouse comes as window messages too; a Win64 game's ShowCursor tells the
  touch controls whether a pointer (menu) is showing
- New, a first test: Plants vs. Zombies: Replanted (Steam), a Unity 6 game recompiled from its own IL2CPP DLLs, with
  the mouse touch layout (tap to click). Add the game folder or download it from your Steam account on its page. Its
  code is large (about 230,000 functions), so the first build takes a long time

## 0.17.1

- Fixed: **Sonic Adventure DX** closed on entering Station Square's train station (Central Station). The game
  starts a task there through a pointer the recompiler had missed. Five more functions hidden the same way (straight
  after a jump table, reached only through the game's object tables) are added too, so other areas don't crash the
  same way. Rebuild the game (the card offers **Rebuild for
  Improvements**) to get the fix
- Games can now ask for a rebuild when a fix to their own config changes what they build into

## 0.17.0

- New: **The Witcher: Enhanced Edition Director's Cut (GOG)** — full D3DX9 effects framework (`ID3DXEffect`, effect
  pools, preshaders), automatic extraction of Visual C++ 2005 DLLs from `__redist`, persistent per-game registry
  storage, click/hold touch controls, and pre-launch **Graphics** settings (Graphics Quality, Resolution, Environment
  effects) on the game card
- New: **RPG Maker XP / VX / VX Ace games** (e.g. Pokemon Zeta / Omicron & Pokemon Essentials fan games) via the
  built-in `mkxp-z` player, with automatic Ruby 1.8 / 1.9 / 3 detection, plain-Ruby `Zlib`, Winsock/Windows stand-ins,
  soft-keyboard support for text entry, and Ruby 1.8 compatibility fixes
- New: **Wii U HTML5 games** (first game: **3Souls**) via a built-in web player with a stand-in for the Nintendo Web
  Framework (GamePad buttons/sticks, touch screen, gyro/accelerometer, microphone/camera, rumble, in-memory video
  playback, and 4 TV/GamePad screen layouts)
- New: **Axe Cop (GOG) & OHRRPGCE games** via a built-in 64-bit Android OHRRPGCE player built from source, with
  touch menu taps and landscape lock
- New: **Shantae and the Pirate's Curse (GOG 1.04g, WIP)** — 32-bit Direct3D 11 support, new "pad" touch layout with
  action symbols, and deadlock protection (`lock_alias`)
- New: **External storage support (SD card / USB OTG)** — pick and launch games from external storage as well as
  internal storage
- New: **Add to Home Screen** — pin direct launch shortcuts to the home screen for any ready game
- New: **Save Backup & Import** — zip backup/restore of a PC game's saves, settings, achievements and stats (plus PC
  save import for supported games like Devil May Cry 4)
- New: **Limit to 60 fps** per-game toggle on PC game pages (also requests 60 Hz display refresh; on by default for
  Shantae) and per-game **Performance** switches (testing, all off by default)
- Direct3D 9 / 10 / 11 & runtime improvements: D3D9 state blocks, hardware instancing (`SetStreamSourceFreq`),
  two-sided stencil, SM2 relative addressing & `defi`/`defb`, `vs_1`/`vs_2` colour clamping, render-target feedback
  loop fixes, `glTexStorage2D`, reduced D3DX9 effect / thunk overhead, fixed D3D10/11 touch scaling & stride-0
  vertices, static TLS, `FindResource`/`LoadResource`, `WM_SIZE` on show, `GetWindowInfo`, `CreateDIBSection`,
  `DirectDraw` device enumeration, and `DirectSound` Miles helpers
- Fixed: **Sonic Adventure DX (Steam)** homing attack cancelling mid-air (disabled duplicate DirectInput gamepad reads
  so Jump no longer fires Attack simultaneously)
- Fixed: **Godot games (e.g. Pronoun Palace)** crashing on launch (`UnsatisfiedLinkError`) by isolating `mkxp-z`'s
  older `libc++_shared.so` as `librgss_cxx_shared.so` so Godot and RPG Maker each use their own C++ runtime
- Fixed: **Pokemon Zeta / RPG Maker** `SystemStackError` in `Marshal.load` (`prepend` + `alias_method` recursion),
  `StringInput` byte/IO errors, `LargePlane` dispose crashes, orphaned `proc` `return`, and soft-keyboard key hold
  duration
- Licence: because the APK now includes `mkxp-z` (GPL), the PocketKiln APK as a whole is distributed under the
  **GNU GPL v3**; PocketKiln's own source files remain under the MIT licence (`NOTICES.md`,
  `third_party/rgss-player/README.md`)

## 0.16.0

- New: Devil May Cry 4 Special Edition (Steam), a work in progress: menus, cutscenes and gameplay run at 1280x720
  in 16:9 (60–80 fps in gameplay on a Galaxy S23), with the new "action" touch layout. Its tutorial move clips and
  title trailer (WMV) don't play yet
- New, a first test: Unity games, starting with Cats (Steam, free), recompiled from the game's own IL2CPP DLLs.
  The first build takes a long time
- Steam: sign in to your Steam account from the menu (password and Steam Guard, or a QR code), and download games
  you own from their page, or any game you own by its app ID or store link
- Steam achievements and stats for 32- and 64-bit games: Steam's progress comes in before playing and what you
  unlock on the phone goes to Steam afterwards; achievements Steam unlocks from a stat unlock on the phone too
- New: Steam Cloud saves, kept in step with your Steam account before and after playing (a save changed on both
  sides goes to the newer one, the other is kept beside it). Without Steam signed in, games play as before
- New: try a game PocketKiln hasn't been set up for (64-bit Unity IL2CPP, GameMaker, Godot 4.7 and other 32/64-bit
  Windows games, and 32-bit unencrypted iPhone .ipa files), with Share Log and Stop Trying It on its page
- New: quit a game with the back gesture; the game closes as on a PC, so it can save
- New "action" touch layout for character action games: floating stick, tap and flick attacks, buttons for jump,
  gun, grab, lock-on and Exceed, two-finger camera, gestures for Devil Trigger, taunt and styles; Pause also skips
  cutscenes; in menus a tap confirms and a swipe moves
- Direct3D 10 on the 32-bit runtime; Direct3D 10 games keep compiled shaders between runs; much faster Direct3D 10
  on phones (DMC4 gameplay from about 13 to 60–80 fps)
- Faster scene changes in Unity games, and a likely fix for Unity games freezing after a few screens (Unity games
  need one rebuild)
- Many Direct3D 10/11 fixes (DMC4's invisible characters, yellow sheets and split screen; integer vertex data;
  depth textures; mip level render targets; uncleared render targets; ddy in shaders)
- Building slows down to keep the battery under about 40 °C
- For tracking down problems: "Capture a frame" for Direct3D 10 games, a Steam section in Share Log, logs of what a
  stalled game's threads are doing, fuller 32-bit crash reports, and frame rate, memory and busy threads in the
  performance line
- Fixed: Devil May Cry 4's PC Settings crashed; 32-bit games' windows didn't get "active window" messages when first
  shown

## 0.15.0

- New: GTR 2 – FIA GT Racing Game (Steam), a work in progress: menus, Open Practice and Driving School are playable
- GTR 2 touch controls, in the car:
  - steering by a wheel to turn with your thumb, by tilting the phone, or by sliding (a button beside the wheel
    switches them)
  - throttle and brake pedals, each pressed as far as where your thumb is on it and both at once if you want;
    a panic brake; + and − or a flick up or down to shift
  - arrows for the menus in the car (the pit menu, a Driving School lesson's Try again / Replay / Return to
    Garage), Pit Request, Speed Limiter, Headlights, the dash display, Mirror, Camera and Esc
  - a tap on empty screen chooses the highlighted menu item; two fingers look left, right or behind; three
    fingers swiped down are Esc
  - drawn as see-through dark grey symbols
- GTR 2: a keyboard button in its menus for typing your driver name; profiles are set up to drive with the
  touch controls (the game's own controller settings)
- New: Godot games, run on Godot's own Android engine; the first is Pronoun Palace (Steam), played offline
- Games that compile shaders as they start (Direct3D 9 with D3DX) are supported
- A game that stops drawing for five seconds writes what each of its threads is doing to the log
- Fixed: games waiting forever on a lock that another thread had wrongly released (GTR 2 froze at its menu)

## 0.14.0

- SWAT 4: The Stetchkov Syndicate sits under SWAT 4's tile, with a switch on the game page between the two
- Mods: a Mods section on each game's page. Add a mod from its .zip, .7z or folder and switch it on or off there;
  off puts the original files back
- SWAT 4: keys and buttons (crouch, stick and the rest) reach the game every time again
- SWAT 4: menu text shows at any resolution (it was missing in the settings tabs at 1600 and wider); 8K isn't
  supported
- SWAT 4: menus open with one tap, and taps land in the right place after changing resolution
- SWAT 4: tapping the screen skips the logos and intro movies
- SWAT 4: multiplayer (experimental): host a game, or join one over LAN or by the host's IP, between phones running
  PocketKiln. Internet servers turn it away for now
- A changelog (this file)

## 0.13.0

- New: SWAT 4: The Stetchkov Syndicate (GOG), the expansion in the GOG Gold Edition, as its own game. Adding the
  SWAT 4 folder again picks it up next to the base game
- The expansion fills the screen like the base game; its touch layout adds Melee, with hold-for-Zulu and the
  lightstick under More
- If a game's files are found but its version is different, the app names the game and the version needed
- iPhone games in other versions than the one tested are accepted, with a note
- Adding a folder registers every supported game in it, not just the first

## 0.12.2

- SWAT 4: you run at full speed again (pushing the stick to the edge was switching you to walk)
- SWAT 4: the movement stick is fixed in the bottom left, so it no longer grabs taps and gestures elsewhere
- SWAT 4: the More panel's Shift button is labelled Walk

## 0.12.1

- Playing a different PC game while another is still running asks to close it and starts the one picked (before,
  the last game played came back)
- SWAT 4: the stick stays out of menus, so the whole screen can be tapped
- The "Update" label only shows when a rebuild brings something

## 0.12.0

- New: SWAT 4 (GOG): installs from the GOG installer, fills the screen with a wider view, gesture touch controls,
  tappable menus
- Builds run in the background, can be paused and resumed, keep compiled files, and slow down when the phone is hot
- An optional rebuild is offered when the recompiler improves
- Faster game code and file loading
- Fixes for Sonic Adventure DX not starting on some phones

## 0.11.1

- NO-SKIN: touch prompts show a finger instead of button icons, and a touch controls screen

## 0.11.0

- NO-SKIN 1.2.4.0 (the current Steam version) with all four achievements

## 0.10.2

- Steam achievements for 64-bit games (NO-SKIN)

## 0.10.1

- Game pages list each game's controls

## 0.10.0

- Touch the game itself in GameMaker games (NO-SKIN)

## 0.9.4

- Fix: locks and run-once flags at reused memory start fresh

## 0.9.3

- Fix: 64-bit games drawing into a deleted texture (black screen on the phone)

## 0.9.2

- Graphics diagnostics for 64-bit games

## 0.9.1

- PC games use their own icon as the cover when there's no box art

## 0.9.0

- GameMaker scripts (data.win) compiled to C

## 0.8.0

- 64-bit Windows games, starting with NO-SKIN (Steam)

## 0.7.5

- Icons and character colours on the touch controls

## Earlier

- 0.7.0: iPhone games (Marble Blast Mobile, Glyder 2, Battlefield: Bad Company 2) from your own .ipa files
- 0.6.0: first public alpha, with Sonic Adventure DX (Steam)
