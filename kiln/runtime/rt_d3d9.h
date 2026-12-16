// PocketKiln runtime - Direct3D 9 internals shared with the D3DX replacement.
// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <vector>

namespace krt {
struct Device;
Device* d3d9_device_from(uint32_t obj);
// kind: 0 float4, 1 int4, 2 bool
void d3d9_set_constants(uint32_t dev, bool pixel, int kind, uint32_t reg, const void* data, uint32_t count);
uint32_t d3d9_create_texture(uint32_t dev, int kind, uint32_t w, uint32_t h, uint32_t depth, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool);
// Fill texture level from tightly packed RGBA8 (top-down)
void d3d9_fill_texture_rgba(uint32_t tex, int face, int level, const uint8_t* rgba, uint32_t w, uint32_t h);
void d3d9_texture_info(uint32_t tex, uint32_t* w, uint32_t* h, uint32_t* levels, uint32_t* fmt);
void com_addref_obj(uint32_t obj);
// Formats: D3D format (guest layout) to/from tightly packed RGBA8 (from: false for a format it doesn't write)
void d3d9_to_rgba(uint32_t fmt, const uint8_t* src, uint32_t w, uint32_t h, uint32_t pitch, std::vector<uint8_t>& out);
bool d3d9_from_rgba(uint32_t fmt, const uint8_t* rgba, uint32_t w, uint32_t h, uint8_t* dst, uint32_t pitch);
uint32_t d3d9_format_pitch(uint32_t fmt, uint32_t w);   // bytes per row (per row of 4x4 blocks for DXT)
bool d3d9_format_is_dxt(uint32_t fmt);
}
