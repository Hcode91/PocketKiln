# 989snd (from OpenGOAL)

A reimplementation of Sony's 989snd / SCREAM sound driver (sound banks, grains, MIDI, SPU voices), taken from the
OpenGOAL project (https://github.com/open-goal/jak-project, `game/sound/989snd`, `game/sound/common`,
`common/common_types.h`, `common/util/BinaryReader.h`). ISC licence: see LICENSE. Copyright the OpenGOAL Team / Ziemas.

PocketKiln's PS2 player uses it for games whose sound goes through the SCREAM IOP module (kiln/runtimeps2/scream.cpp).

Changes from upstream:
- `fakeplayer.*` and `sndplay.cpp` (tools) are left out.
- `player.h`: `Tick` is public (the host's mixer calls it; no sound device is opened).
- `prelude.h` is included before each source file (standard headers upstream gets through jak-project).
- Small stand-ins replace the headers it includes from the rest of jak-project and its third-party folder:
  `common/util/Assert.h`, `common/log/log.h`, `fmt/format.h`, `third-party/magic_enum.hpp`,
  `third-party/cubeb/cubeb/include/cubeb/cubeb.h`.
