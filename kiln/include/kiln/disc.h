// PocketKiln - CD images (CloneCD .ccd/.img, BIN/CUE, plain .iso): a game installed from its CD
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace kiln {

// Extracts the CD image described by [path] (a .ccd or .cue, with its .img/.bin beside it, or an .iso) into
// [out_dir]: the data track's files (ISO 9660), and, if the disc has audio tracks, cdda.bin (the image from the
// first audio track on, raw 2352-byte sectors) with cdda.toc listing the tracks, for CD audio (rt_cdaudio.cpp).
// Returns "" or what went wrong. progress(done, total) in bytes.
std::string disc_extract(const std::string& path, const std::string& out_dir,
                         const std::function<void(uint64_t, uint64_t)>& progress = nullptr);

}  // namespace kiln
