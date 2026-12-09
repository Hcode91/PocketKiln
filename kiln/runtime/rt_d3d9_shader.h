// PocketKiln runtime - Direct3D 9 shader model 1/2/3 bytecode -> GLSL ES 3.00 translator.
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace krt {

struct ShaderDecl { int reg; int usage; int index; };
struct ShaderSampler { int reg; int type; }; // type: 2 = 2D, 3 = cube, 4 = volume
struct ShaderDefF { int reg; float v[4]; };
struct ShaderDefI { int reg; int v[4]; };
struct ShaderDefB { int reg; int v; };

struct TranslatedShader {
    bool ok = false;
    bool pixel = false;
    int major = 0, minor = 0;
    std::string glsl;
    std::string error;
    std::vector<ShaderDecl> inputs;   // VS: attribute registers; PS: input registers
    std::vector<ShaderDecl> outputs;  // VS outputs (o# registers)
    std::vector<ShaderSampler> samplers;
    std::vector<ShaderDefF> deff;
    std::vector<ShaderDefI> defi;
    std::vector<ShaderDefB> defb;
    std::vector<uint32_t> tokens;     // original bytecode (for GetFunction / D3DX)
};

// Translate a D3D9 shader. `tokens` points at the version token.
TranslatedShader translate_d3d9_shader(const uint32_t* tokens, size_t max_tokens);

// Returns the varying name used to link VS outputs and PS inputs for a semantic.
std::string varying_name(int usage, int index);

} // namespace krt
