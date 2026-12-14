// PocketKiln 64-bit runtime - Direct3D shader bytecode (DXBC, shader model 4/5) to GLSL ES 3.00.
// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace k64 {

struct DxbcSigElem {
    std::string name;      // semantic, upper case
    uint32_t index = 0;    // semantic index
    uint32_t sysval = 0;   // D3D_NAME (0 none, 1 position, ...)
    uint32_t reg = 0;
    uint8_t mask = 0;
    uint32_t ctype = 3;    // D3D_REGISTER_COMPONENT_TYPE: 1 uint, 2 sint, 3 float
};

// A compute shader's unordered access view (u#)
struct DxbcUav {
    int slot = 0;
    int kind = 0;          // 0 typed, 1 raw, 2 structured
    int dim = 0;           // typed: resource dimension (1 buffer, 3 2D, 5 3D, 8 2D array)
    int ret = 0;           // typed: 0 float, 1 uint, 2 sint
    uint32_t stride = 0;   // structured: bytes per record
    bool read = false, written = false, atomic = false;
};

struct DxbcShader {
    bool vertex = false;
    bool compute = false;
    uint32_t group[3] = {1, 1, 1};          // compute: thread group size
    // compute: the UAVs. The GLSL needs, before it's compiled (after the #version line), for each UAV n:
    // textures K_FMT_U<n> (an image format qualifier, e.g. rgba16f); typed buffers K_BFMT_U<n> (1 one 32-bit word,
    // 4 four words, 2 RGBA16F, 5 RGBA8 unorm, 6 RG16F, 7 R16 uint); buffers K_OFF_U<n> (first word in the buffer)
    std::vector<DxbcUav> uavs;
    std::string glsl;                       // complete GLSL ES 3.00 source
    std::string error;                      // set when the bytecode uses something not translated
    std::string warning;                    // translated, but not exactly (more samplers than GLES allows)
    std::vector<DxbcSigElem> inputs, outputs;
    uint32_t cb_size[16] = {};              // vec4 count per constant buffer slot used (0 = unused)
    // texture/sampler pairs sampled: uniform "<stage>_t<T>_s<S>"
    std::vector<std::pair<int, int>> tex_samplers;
    std::vector<int> tex_dims;   // per tex_samplers entry: the resource dimension (3 2D, 5 3D, 6 cube, 12 structured)
};

// Translates one shader. stage_prefix ("v" or "p") keeps uniform names of the two stages apart. For a vertex shader,
// bgra_inputs has bit n set for input registers fed BGRA vertex data (those get a .zyxw swizzle).
bool dxbc_translate(const uint8_t* blob, size_t size, DxbcShader& out, uint32_t bgra_inputs = 0);

// Name of the varying carrying a signature element between the stages
std::string dxbc_varying(const DxbcSigElem& e);

} // namespace k64
