// Wii U shaders (Latte, an R700-family graphics chip) to GLSL.
//
// A game ships its shaders compiled for the console, as GX2VertexShader / GX2PixelShader structures: a block of register
// values followed by the program. latte_vertex/latte_pixel turn one program into GLSL that both OpenGL ES 3.2 and desktop
// OpenGL 4.5 take. Everything the game sets while it runs (uniform registers, textures, vertex layouts) stays outside:
// the result says what the shader reads and under which numbers.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
namespace kiln {
struct LatteTexture {
    int unit = 0;       // GX2 texture unit
    int sampler = 0;    // GX2 sampler unit used with it
    enum Kind { D1, D2, D2Array, D3, Cube } kind = D2;
    bool compare = false;   // depth comparison
};
struct LatteShader {
    std::string glsl;               // empty when it couldn't be translated: see error
    std::string error;
    std::vector<LatteTexture> textures;
    std::vector<uint8_t> inputs;    // vertex: attribute numbers; pixel: varying numbers
    std::vector<uint8_t> outputs;   // vertex: varying numbers; pixel: colour outputs
    int uniforms = 0;               // uniform registers (vec4) read, 256 when indexed
};
// the numbers a GX2SamplerVar's type uses
inline LatteTexture::Kind latte_kind(uint32_t gx2) {
    return gx2 == 0 ? LatteTexture::D1 : gx2 == 3 ? LatteTexture::D3 : gx2 == 4 ? LatteTexture::Cube : gx2 == 10 ? LatteTexture::D2Array : LatteTexture::D2;
}
struct LatteOptions {
    bool es = true;                             // GLSL ES 3.20, otherwise 4.50
    uint32_t int_attributes = 0;                // vertex: attributes fetched as whole numbers rather than floats
    const std::vector<uint8_t>* varyings = nullptr; // pixel: what the vertex shader it's used with writes
};
// regs: the structure's register block in console (big endian) order; program: the microcode as the chip reads it.
// kinds: what each texture unit is (from the structure's sampler list), D2 when not given.
LatteShader latte_vertex(const uint8_t* regs, const uint8_t* program, size_t size, const LatteOptions& o, const std::vector<LatteTexture>& kinds);
LatteShader latte_pixel(const uint8_t* regs, const uint8_t* program, size_t size, const LatteOptions& o, const std::vector<LatteTexture>& kinds);
}
