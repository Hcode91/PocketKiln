# Changelog

What changed in each version of PocketKiln. New changes go under **Unreleased** until a release is published.

## Unreleased

- Direct3D 9 games: the D3DX effects framework (ID3DXEffect and effect pools) for compiled effects, the .fxo /
  .bfx files games ship: parameters, techniques and passes, their render, sampler and texture states, shaders with
  their constants, and preshaders (the part of a shader the compiler moved to the CPU), worked out as D3DX does.
  Needed by The Witcher, which is being worked on
- Games whose installer leaves a needed DLL inside a redistributable (the Visual C++ 2005 runtime in a GOG game's
  __redist folder): PocketKiln takes the exact files out of it before building the game, so no PC is needed. Only
  files with the checksums the game was made with are used
- Game configs can give registry values the game's installer would have written (its language, its folder),
  as text or as numbers ("dword:N")
- New game (being worked on, not playable yet): The Witcher: Enhanced Edition Director's Cut (GOG). On the
  desktop test build it now reads its archives and language files, starts Direct3D 9 and its sound, and stops
  where it needs archives not tested here yet (voices, textures, meshes). Touch controls are set up for it: tap
  to click, hold to right-click, buttons for the sword styles, signs, menus and quick save
- DirectDraw's device list and video memory figure (asked for by The Witcher before it starts Direct3D 9),
  DirectSoundCreate and DirectSoundEnumerateA (Miles Sound System), and D3DX matrix stacks
- Full paths keep a trailing backslash when one was given, as on Windows (The Witcher builds its archive paths
  from them), and HeapSize reports the size that was asked for rather than the size set aside
- A game that quits with an error code shows where it came from in the log
- The Witcher: fixed the black screen after the intro videos. The game sizes its interface when its window is told
  its size (WM_SIZE) after it's shown; PocketKiln never said, so the interface had a size of 0 and every menu
  position worked out as not-a-number. A game config can now ask for WM_SIZE when the window is shown
  ("show_sends_size"), as Windows sends it
- The Witcher: the main menu's picture (the medallion and the village behind it) now shows. D3DX effects'
  CommitChanges sent every shader constant again, wiping out the matrices the game sets itself between draws; now
  it sends only the parameters set since the last commit (and what their preshaders work out), as D3DX does
- Direct3D 9 shaders: the colours a vs_1_x / vs_2_x vertex shader outputs are clamped to 0..1, as Direct3D 9 does.
  Lit colours above 1 brightened the textures they were multiplied with: The Witcher's menu sky came out white
  instead of stormy
- Direct3D 9 hardware instancing (SetStreamSourceFreq): per-instance streams step once per instance and indexed
  draws draw every instance. It did nothing before, so instanced objects (The Witcher's ground clutter, it looks
  like) were drawn from the wrong data. Not yet checked in the game
- Games whose config gives registry values can now write to the registry too, and what they write is kept in
  their save folder: The Witcher's options (video, sound, key bindings) last between runs
- The Witcher: a tap on a menu item clicks it (the pointer goes to the finger first)
- Direct3D 9 UpdateTexture pairs levels by size when the two textures have different level counts
- Desktop test switches for finding where bad numbers come from: KILN_ARGS (a function's arguments when it's
  entered), KILN_FPTRAP, KILN_NANCHECK, KILN_MSLOG, KILN_PEEK / KILN_POKE, KILN_DRAWSHADERS, KILN_FXLOG and KILN_UPDLOG (none exist in the
  Android build)
- Direct3D 9 state blocks work: a block made with CreateStateBlock keeps all, pixel or vertex state, and a recorded
  one (BeginStateBlock .. EndStateBlock) keeps only what was set while recording and leaves the device as it was,
  as on Windows. Before, they did nothing
- Touch controls for games played by clicking on things: a tap can click where it lands, and a press and hold
  can right-click there
- More Windows functions: wide-string and path helpers, memory status, file times, user folders, display modes,
  more D3DX maths, and stand-ins for crash reports and OLE automation
- Performance switches (testing), per game on its card, all off unless you turn them on, so games run exactly as
  before by default: Skip Flush calls, Skip repeated GL state calls, Streamed vertex data in one buffer (Direct3D
  10), DXT textures to the GPU compressed and Half-size big textures (Direct3D 9), Medium precision pixel shaders,
  Skip reading pixels back, and Mali / tile-based GPU help (discards depth and colour the GPU needn't keep, and
  clears in the same pass as the drawing). Each says what it does; try them one at a time
- NOTICES now names Apache Commons Compress (Apache-2.0), which unpacks .zip and .7z mods; the build no longer
  declares XZ for Java twice (1.12 is the one used)
- New platform: Wii U HTML5 games. First game: 3Souls (your own dump of the Wii U eShop game, ideally with its update
  beside it, which adds episodes 2 and 3). Wii U web games were written for the Nintendo Web Framework, a browser
  with Nintendo's extras, so PocketKiln runs the game's own files in a web view with a stand-in for those extras,
  written for PocketKiln: the GamePad's buttons and sticks, its touch screen, gyroscope and accelerometer (the
  phone's), its microphone and camera (the phone's, asked for only when the game opens them; without the
  microphone, hold Blow), rumble, and the TV and GamePad screens together. Screens (top left) switches between
  GamePad and TV side by side, TV only, and GamePad with a small TV. The on-screen buttons are the GamePad's, where
  they are on a GamePad (B at the bottom, A on the right); a real controller works too. Saves stay in PocketKiln
  and can be backed up. Nothing is compiled. Not yet tried on a phone
- Fixed: Pokemon Zeta / Omicron (and other Pokemon Essentials games) stopped at start-up with "uninitialized
  constant Zlib": the RPG Maker player's Ruby has no zlib. The compatibility script now brings its own, in plain
  Ruby (inflate, deflate, crc32), checked against real zlib on every one of the games' scripts
- Fixed: Pokemon Zeta / Omicron then stopped at "Failed loading ws2_32": their online features (Mystery Gift,
  trades) make Windows network calls as the scripts load. Those calls now fail the way Windows reports no network,
  and any other Windows library the player can't find answers 0 (noted in the log) instead of stopping the game
- Fixed: Pokemon Zeta / Omicron then stopped at "undefined method critical for Thread": Ruby 1.8's
  Thread.critical and Thread.exclusive (and File.exists?, Dir.exists?, Fixnum) are back for RPG Maker games
- Fixed: 3Souls stayed on two black screens: the web view never loaded the game's intro video from its folder, and
  the game waits for it. Videos are now loaded like the game's other files and played from memory
- Wii U games: a fourth screen layout, GamePad and TV side by side at the same size (Screens button)
- Fixed: Pokemon Zeta then stopped leaving its title screen ("No instance data for variable"): disposing a plane or
  sprite whose class skipped the player's own set-up (Essentials' LargePlane) now passes, as in RPG Maker
- Fixed: Pokemon Zeta then stopped reading its data ("String can't be coerced into Integer"): Essentials' own
  string reader takes a byte the Ruby 1.8 way; that line is now changed to read it as a number
- RPG Maker games: the phone's keyboard comes up while a game's typing window is open (naming your character in
  Pokemon Essentials games) and goes away when it closes; its keys reach the game as key presses
- Fixed: typing on the phone's keyboard did nothing in RPG Maker games (and OHRRPGCE): each key was pressed and
  released in the same instant, too fast for games that check keys once a frame. Keys are now held for a moment
- Fixed: Pokemon Zeta stopped after naming ("instance of IO needed"): Essentials' StringInput gets the getbyte that
  Ruby's Marshal.load now asks for
- Fixed: Pokemon Zeta stopped on changing map ("LocalJumpError: unexpected return" in PokemonRoaming): Essentials'
  event handlers use return inside proc {}, which in Ruby 1.8 just ended the handler. It does again
- RPG Maker games: PocketKiln now works out which Ruby each game was written for (XP and VX: Ruby 1.8, VX Ace:
  Ruby 1.9, games already made for mkxp-z: Ruby 3) and makes the Ruby 1.8 changes only for Ruby 1.8 games
- RPG Maker (Ruby 1.8 games), from a sweep of every Pokemon Zeta / Omicron script for Ruby 1.8 behaviour: a
  string's character compared or added with a number acts as its byte (GIF detection, text marks), arrays as text
  run their items together, text read with Marshal.load is UTF-8 (accented names no longer clash with the scripts'
  own text), and Array#choice / indexes / indices are back
- Fixed: Axe Cop didn't start in builds where the OHRRPGCE player had just been rebuilt (the player's libraries
  were left out of the app); it showed portrait, its title menu cycled by itself (the phone's tilt sensor counted as
  a joystick), and its menus ignored taps

- New: RPG Maker XP / VX / VX Ace games (such as Pokemon Essentials fan games) run on mkxp-z, the open-source RPG
  Maker player, now in the app. Add the game's folder (with Game.ini) and choose Try It: it plays from its folder in
  place and saves there, as on a PC. Before the game's scripts, a compatibility script answers the Windows calls
  these games make (window, keyboard, Game.ini, cursor) and fixes old Ruby syntax the player's newer Ruby refuses.
  On-screen controls: d-pad, OK (Enter), Cancel/Menu (Esc), Run (Shift, hold), F5, Q and W; a tap is a click
- Licence: because the APK now includes mkxp-z (GPL), the PocketKiln APK as a whole is distributed under the GNU GPL
  v3. PocketKiln's own source files stay MIT (NOTICES.md, third_party/rgss-player/README.md)

- New option on a PC game's page: Limit to 60 fps, for games made for 60 Hz monitors that run too fast on a 120 Hz
  screen (they move on one step per frame shown). It also asks the screen for 60 Hz so the frames stay even. On by
  default for Shantae and the Pirate's Curse, which ran at double speed

- New game: Axe Cop (GOG; other versions of its axecop.rpg too). It's made with the OHRRPGCE engine, so its game
  file runs on an OHRRPGCE player now built into PocketKiln: the engine's own source, built for 64-bit Android on
  SDL2 (the engine's official Android player is 32-bit only, which the newest phones can't run). Nothing is
  compiled on the phone. On-screen controls match the game's Controls screen: d-pad to move (hold to run), A OK,
  B cancel, X (hold) to swap the party leader, Y the main menu, and a tap is a click. Saves stay in PocketKiln and
  can be backed up like other games'. Not yet tried on a phone
- Fixed: Axe Cop hung while starting (it looked like a crash): the engine's own start-up code ran before FreeBASIC's
  runtime was set up. The runtime now starts first
- Any other OHRRPGCE game can be tried too: adding its folder finds the .rpg file and offers to run it, with OK and
  Cancel buttons and the d-pad

- New game: Shantae and the Pirate's Curse (GOG version 1.04g, DRM-free). Work in progress: on the desktop runner it
  runs from the logos through the title, file select and options into gameplay, drawn correctly. Not yet tried on a
  phone
- New "pad" touch layout, built from a game's own controls (listed in its config): a d-pad where the left thumb
  lands, the game's actions on the controller's face and shoulder buttons with symbols for what they do, Start and
  Back at the top, and a tap anywhere else is a mouse click (for menus that take the pointer). Shantae uses it: jump,
  attack (hair whip), shoot / interact, lamp, scimitar, hat, pause and submenu, as on its Options screen
- Direct3D 11 for 32-bit games, on the Direct3D 10 layer (device, immediate and deferred contexts, blend and depth
  views, mapping buffers and textures)
- Fixed: Direct3D 10/11 games ignored taps and the mouse (the touch position was never scaled to their screen)
- Fixed: vertex data shared by every vertex (a stride of 0) drew broken triangles in Direct3D 10/11 games
- 32-bit runtime: static thread-local data (__declspec(thread)), real resource lookup in the exe
  (FindResource/LoadResource), a window that subclasses itself while being created now gets its WM_CREATE,
  re-initialised critical sections, cursor bitmaps, raw input, and more Windows calls
- Game configs can merge two of a game's locks into one ("lock_alias"), for a game whose own locking can deadlock
  (Shantae, about one start in five)

- New: Back Up Saves and Import Saves on a PC game's page, for playing without signing in to Steam (or keeping a
  copy). A backup is a .zip of the game's saves, settings, achievements and stats; importing one keeps what was on
  the phone first (as a backup in PocketKiln's own files). Games whose config says where the PC keeps their saves
  ("pc_saves"; Devil May Cry 4 for now) can also import save files copied from a PC; a save with the same name is
  kept as "<name>.before-import". Not while the game is running
- "action" touch layout: the buttons show symbols for what they do (rising chevrons to jump, a pistol, a grabbing
  hand, a target that fills in while locked on, a lightning bolt for Exceed; a tick and a back arrow in menus)

- Steam achievements and stats for 32-bit games too: what a game sets through Steam is kept in steam_stats.txt, and
  with your Steam account signed in it's merged with Steam before playing and sent to Steam afterwards (as 64-bit
  games already did). A Steam game whose config has no achievement list uses the list from Steam
- New: Steam Cloud saves for Steam games (32- and 64-bit Windows). Before playing, saves that changed on Steam come
  down into the game's save folder; after playing, saves changed on the phone go up. Which files belong to the
  cloud comes from Steam (the files it has, and the game's cloud rules). A save changed on both sides goes to the
  newer one, and the other is kept next to it (".steam-cloud-copy" / ".before-steam-cloud"). What happens is in the
  Steam log (Share Log)
- Fixed: Devil May Cry 4's PC Settings crashed: the Direct3D 10 "monitor" offered only the phone's own screen size,
  which the game skips as wider than 2:1, leaving it no modes to name. It now offers the usual sizes up to 1920x1080
- "action" touch layout: a swipe in menus moves the highlight with the d-pad (Devil May Cry 4's menus ignore a quick
  stick push)

- New: "action" touch layout for character action games (Devil May Cry 4): a floating stick; tap the right side for
  melee and flick for launcher / lunge / air attack; Jump, Gun (double-tap holds it to charge), Bringer, Lock-On
  (tap to stay locked, double-tap changes target) and Exceed; two fingers move the camera, tap to reset it, spread
  for Devil Trigger; three fingers down to taunt; swipe in from the edges for styles and weapons; Pause on top also
  skips cutscenes. In menus a tap confirms and a swipe moves the highlight
- Devil May Cry 4 runs at 1280x720 in 16:9 and fills the phone's height (the widest its menus and scenes allow)
- Direct3D 10 games keep compiled shaders between runs (no hitch the first time an effect appears)
- Menu detection can read a 4-byte value ("mode_size"); "fill_screen" settings can create the file; Direct3D 10
  lists several display modes when a game fills the screen; the virtual screen size is reported
- The performance line in logs shows memory in use
- Direct3D 10 speed: the part of a dynamic buffer each draw uses is streamed into a small buffer of its own (with
  base-vertex draws) instead of written into the game's big buffer while earlier draws still use it, which made the
  phone's driver wait (DMC4: ~18 ms a frame for 5 KB of data)
- A thread polling for window messages in a tight loop with none coming now naps for 1 ms now and then (DMC4's
  window thread kept a whole core busy doing this)
- Direct3D 10 speed: buffer data goes up with plain uploads again (the unsynchronized mapping made phones slower),
  and only small buffers get fresh storage on "discard" (Devil May Cry 4 discards a 10 MB one, which cost far more
  than the few KB it changes). The performance report now splits buffer upload costs out
- Faster Direct3D 10: strips cut with the all-ones index (as Direct3D 10 does) now use OpenGL's primitive restart,
  and the cut index no longer counts as a vertex. It made each of Devil May Cry 4's UI draws send its whole 2 MB
  vertex buffer to the GPU again. Dynamic buffers are also written without waiting for the GPU
- The performance report adds the drawing time per frame, split into its steps, and the shaders whose draws cost most
- Faster Direct3D 10 drawing on phones: no OpenGL error check after every draw (each one made the phone's graphics
  driver catch up with all the work so far), buffers the game rewrites with "discard" get fresh storage instead of
  waiting for the GPU, and the vertices an index range uses are worked out once instead of on every draw
- The performance line in logs now also gives the frame rate and which threads keep a processor busy
- Fix: vertex data in whole-number formats (UINT/SINT) reached shaders as garbage, so Devil May Cry 4's particles
  were thrown across the screen as big yellow sheets (Direct3D 10 and 11)
- New: "Capture a frame" in the back-button dialog of Direct3D 10 games. It records the next two frames draw by draw
  (a log, a small picture of every step, the shaders as the phone compiled them) and offers the zip to share, for
  tracking down graphics problems that only show on a phone's GPU
- Fix: Devil May Cry 4's characters were invisible: shaders that read a texture at a fixed texel offset (how it
  fetches the rows of its animation matrices) ignored the offset (Direct3D 10 and 11)
- Fix: Devil May Cry 4's picture went yellow over parts of the screen: depth textures read as plain values (its
  soft particles and fog) need unfiltered sampling on phones and the desktop runner, or they read as zero.
  32-bit float textures are read unfiltered too on GPUs that can't filter them
- Fix: Direct3D 10 drawing to a smaller mip level of a texture (bloom and blur steps) drew to the full-size level,
  and a texture view limited to some mip levels read all of them
- Fix: Direct3D 10 render targets start cleared (a phone's GPU memory isn't zeroed like a PC driver's: Devil May
  Cry 4 showed it as yellow and flickering), and textures a game loads in the background are sent to the GPU at
  the next frame instead of waiting in memory until first drawn (less RAM)
- Fix: shaders using screen-space y slopes (ddy) didn't compile, so those draws were skipped (Direct3D 10 and 11)
- Fix: Devil May Cry 4's picture was split down the middle, flickered and could turn yellow: a texture that is
  also being drawn to is now not read, as on Direct3D 10
- Fix: Devil May Cry 4 crashed when a mission started: it asks Direct3D 10 which textures and buffers a shader uses
  (answered now), and on one processor it took a single-core loading path that crashes on the first mission's
  character models. It's now told it has 4 processors ("cpu_count" in a game's config), with its rendering kept on
  the main thread; the first mission's opening scene now plays
- Crash reports of 32-bit games now name the game function that crashed, the thread's registers, the Windows
  function it last called and the game code on its stack
- Changed: building a game now slows down by the battery's temperature (kept under about 40 °C, since batteries
  wear faster when warm for long), instead of by the phone's general heat forecast; the progress line shows it
- Fix: 32-bit games' windows now get the "you're the active window" messages when first shown, as on Windows
  (Devil May Cry 4 ignored the controller without them)
- Fix: shaders (Direct3D 10 and 11) that pick between two values with a negate or abs on them got wrong results
- New (work in progress): Devil May Cry 4 Special Edition (Steam, 32-bit, Direct3D 10). On the desktop runner it
  starts, finds Steam, shows the Capcom logo and the autosave notice, and reaches the title screen with its
  3D city background, and its menus work with the controller (Start, character, costume, difficulty). For it, the 32-bit runtime gained Direct3D 10 and DXGI on OpenGL ES
  (built like the 64-bit runtime's Direct3D 11, with the same shader translator), stand-in Steam interfaces
  (signed in, offline, English), textures and buffers made on loading threads (made on the GL thread when
  first used), 1D and 3D textures, ReadFileEx with completion routines (how MT Framework
  loads its files), and SSE2 conversions and min/max/byte shifts, semaphores, .ini file reading and
  writing, SetFilePointerEx and other KERNEL32 functions, a "Steam running" option for games that quit without
  Steam, and stand-ins for its window menus, movie capture and network adapter queries
- Fix (likely) for Unity games freezing after a few screens on the phone: 64-bit game code now keeps x86's memory order
  between threads (loads as acquires, stores as releases; LDAPR on phones that have it). Unity's job system lost
  wake-ups without it: every worker asleep while the main thread waited for their work. Unity games (several DLLs)
  have to be rebuilt once for it; other 64-bit games (GameMaker) keep running as they are and show the optional
  rebuild for improvements. Rebuilt games may run a little slower
- New: quit a game. The back gesture asks "Quit the game?" (in games played by touching the game itself, where back
  opens the game's pause menu, a second back within 2 seconds asks). The game is asked to close as on a PC, so it can
  save, and its process ends within 3 seconds either way, freeing its memory
- New: Steam achievements and stats for 64-bit Steam games, with your Steam account signed in. Before the game starts,
  Steam's achievements and stats come into its save (so the game sees what you've unlocked elsewhere), and the game's
  list fills PocketKiln's achievements screen and pop-ups even when its config has none. What you unlock or raise on
  the phone is sent to Steam when you're back in the library (never lowered or taken away). Offline the game starts
  with what's on the phone after at most 10 seconds, and sends it next time
- Faster scene changes in Unity games: block-compressed (DXT/BC) textures go to the GPU as they are when the phone's
  driver takes them, and otherwise are decoded on four threads. Cats' main room had about 110 million texture pixels
  to decode each time
- Runtime: CreateWaitableTimerExW and SetWaitableTimerEx
- Steam achievements that Steam unlocks from a stat (Cats' "Click 1 time" and "Click 1000 time") unlock on the phone
  too, with the pop-up, when the stat gets there
- Share Log has a Steam section: what Steam sent before playing (each achievement, locked or unlocked, and the stats),
  what was sent after, and any error
- Game log: the number of frames shown every 30 seconds, and when no new frame has been shown for 8 seconds (with the
  app in front), what each of the game's threads is doing, once, so a frozen game's log says where it stopped

- Builds: the phone's temperature is checked every second, and the number of files compiled at once follows Android's
  forecast of how close the phone is to being throttled, stepping down gradually instead of dropping from 8 to 3. The
  "phone is warm" note shows only while it's really holding the build back, with how many run at once, and goes away
  once the phone cools

- New: try a game PocketKiln hasn't been set up for. When a folder (or a Steam download) has no supported game, PocketKiln
  looks at what it's made with: a 64-bit Unity IL2CPP game, a GameMaker game, a Godot 4.7 game, or any other 32- or
  64-bit Windows game is offered to be tried on the recompiler for its kind; others (Unity on Mono, for one) say why
  they can't be yet. iPhone games too: an .ipa that isn't on the list can be tried on the iPhone recompiler if it's a
  32-bit ARM app without the App Store's encryption (64-bit and encrypted apps say so). A game being tried builds and
  plays like any other, and its page has Share Log (the last build
  and the last run) and Stop Trying It. Shared logs now keep the start of the game's log as well as the end

- New, a first test: Unity games, starting with Cats (Steam, free). Unity's player and the game's IL2CPP code are
  recompiled from the game's own DLLs; Direct3D 11 is drawn with OpenGL ES and FMOD's sound goes through WASAPI.
  A finger is the mouse (the "mouse" touch layout). Steam appears signed in and offline: the click count and other
  stats are kept on the phone. The first build takes a long time (about ten million instructions to compile)
- Steam: sign in to your Steam account (password and Steam Guard, or a QR code scanned with the Steam app) from the
  menu, and download a game you own on Steam from its page (GTR 2, Sonic Adventure DX, Pronoun Palace, NO-SKIN). It
  goes into PocketKiln/Steam on your storage and is added like a game folder. Other games you own on Steam can be
  downloaded by their app ID or store link (Steam account in the menu), to look at before PocketKiln supports them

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
