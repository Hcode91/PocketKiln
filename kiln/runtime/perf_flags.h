// PocketKiln runtime - per-game performance switches (the app's "Performance (testing)" options).
// All are off unless the player turns them on for a game, so a game draws exactly as before by default.
// On the phone they come from Kiln.setPerfFlags; in the desktop harness from KILN_PERF_FLAGS (a number).
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

namespace kplat {

enum PerfFlag : uint32_t {
    PERF_SKIP_FLUSH    = 1u << 0,   // Direct3D 10/11 Flush() does nothing (the driver still flushes at Present)
    PERF_SKIP_READBACK = 1u << 1,   // don't copy GPU pixels back for the game to read (it keeps the last copy)
    PERF_STREAM_RING   = 1u << 2,   // Direct3D 10: changing vertex/index data goes into one mapped buffer
    PERF_STATE_CACHE   = 1u << 3,   // Direct3D 10/11: GL state calls are skipped when nothing changed
    PERF_TILE_DISCARD  = 1u << 4,   // tell tile-based GPUs (Mali, PowerVR) depth/stencil needn't be kept
    PERF_DXT_GPU       = 1u << 5,   // Direct3D 9: DXT textures go to the GPU compressed (where it can)
    PERF_HALF_TEX      = 1u << 6,   // Direct3D 9: big mipmapped textures at half size
    PERF_MEDIUMP       = 1u << 7,   // pixel shaders in medium precision (16-bit maths on most phone GPUs)
};

uint32_t perf_flags();

inline bool perf(PerfFlag f) { return (perf_flags() & f) != 0; }

// A pixel shader's source with the "medium precision" switch applied (unchanged when it's off). Integer maths keeps
// high precision, and the uniforms of the two stages have different names, so the program still links.
inline std::string perf_fs(const std::string& fs) {
    if (!perf(PERF_MEDIUMP)) return fs;
    std::string s = fs;
    const std::string hi = "precision highp float;";
    size_t at = s.find(hi);
    if (at != std::string::npos) s.replace(at, hi.size(), "precision mediump float;");
    return s;
}

} // namespace kplat
