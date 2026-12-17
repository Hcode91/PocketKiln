/* Texture upscaling (the player's "Texture upscaling" setting, PPN_TEX_UPSCALE = 2..4): a game's textures are
 * enlarged with xBRZ (third_party/xbrz) as they're uploaded, as PPSSPP does, so 2D art and text stay sharp on a big
 * screen. Only textures the game fills with pictures are enlarged (glTexImage2D with data, in 8-bit RGB / RGBA or
 * the 16-bit 565 / 4444 / 5551 formats, which become RGBA8); a texture made empty (a render target, or one filled
 * piece by piece) keeps its size, and so do alpha and luminance ones. Every mip level of an enlarged texture is enlarged
 * by the same factor, and pieces filled later with glTexSubImage2D are enlarged and placed to match. Texture
 * coordinates are fractions, so the game never notices. */
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "xbrz.h"

extern "C" {
void rt_log(const char *fmt, ...);
void *platform_gl_proc(const char *name);
}

namespace {
std::mutex mu;
std::unordered_map<uint32_t, int> factor_of;   // texture name -> its factor (1: left alone)

int setting() {
    static int f = -1;
    if (f < 0) {
        const char *e = getenv("PPN_TEX_UPSCALE");
        f = e ? atoi(e) : 1;
        if (f < 2 || f > 4) f = 1;
        if (f > 1) rt_log("[gl] textures upscaled %dx with xBRZ", f);
    }
    return f;
}
int unpack_alignment() {
    static void (*get)(unsigned, int *);
    if (!get) get = (void (*)(unsigned, int *))platform_gl_proc("glGetIntegerv");
    int a = 4;
    get(0x0CF5, &a);   // GL_UNPACK_ALIGNMENT
    return a > 0 ? a : 4;
}
// the game's pixels as 0xAARRGGBB; false for a format that isn't enlarged
bool to_argb(uint32_t ff, uint32_t ty, uint32_t w, uint32_t h, const uint8_t *px, std::vector<uint32_t> &out) {
    int bpp = 0;
    if (ty == 0x1401 && ff == 0x1908) bpp = 4;                                   // RGBA / UNSIGNED_BYTE
    else if (ty == 0x1401 && ff == 0x1907) bpp = 3;                              // RGB / UNSIGNED_BYTE
    else if ((ty == 0x8363 && ff == 0x1907) || ((ty == 0x8033 || ty == 0x8034) && ff == 0x1908)) bpp = 2;   // 565 / 4444 / 5551
    else return false;
    uint32_t al = (uint32_t)unpack_alignment();
    size_t stride = ((size_t)w * bpp + al - 1) / al * al;
    out.resize((size_t)w * h);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *r = px + y * stride;
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t R, G, B, A = 255;
            if (bpp == 4) { R = r[4 * x]; G = r[4 * x + 1]; B = r[4 * x + 2]; A = r[4 * x + 3]; }
            else if (bpp == 3) { R = r[3 * x]; G = r[3 * x + 1]; B = r[3 * x + 2]; }
            else {
                uint32_t v = r[2 * x] | (uint32_t)r[2 * x + 1] << 8;
                if (ty == 0x8363) { R = (v >> 11) * 255 / 31; G = ((v >> 5) & 63) * 255 / 63; B = (v & 31) * 255 / 31; }
                else if (ty == 0x8033) { R = (v >> 12) * 17; G = ((v >> 8) & 15) * 17; B = ((v >> 4) & 15) * 17; A = (v & 15) * 17; }
                else { R = (v >> 11) * 255 / 31; G = ((v >> 6) & 31) * 255 / 31; B = ((v >> 1) & 31) * 255 / 31; A = (v & 1) ? 255 : 0; }
            }
            out[(size_t)y * w + x] = A << 24 | R << 16 | G << 8 | B;
        }
    }
    return true;
}
// enlarged, as RGBA bytes
std::vector<uint8_t> enlarge(const std::vector<uint32_t> &argb, uint32_t w, uint32_t h, int f) {
    std::vector<uint32_t> big((size_t)w * f * h * f);
    xbrz::scale((size_t)f, argb.data(), big.data(), (int)w, (int)h, xbrz::ColorFormat::ARGB);
    std::vector<uint8_t> rgba(big.size() * 4);
    for (size_t i = 0; i < big.size(); ++i) {
        uint32_t c = big[i];
        rgba[4 * i] = (uint8_t)(c >> 16); rgba[4 * i + 1] = (uint8_t)(c >> 8); rgba[4 * i + 2] = (uint8_t)c; rgba[4 * i + 3] = (uint8_t)(c >> 24);
    }
    return rgba;
}
struct Unpack {   // tight rows while uploading the enlarged pixels
    int old = 4;
    void (*store)(unsigned, int);
    Unpack() { store = (void (*)(unsigned, int))platform_gl_proc("glPixelStorei"); old = unpack_alignment(); store(0x0CF5, 1); }
    ~Unpack() { store(0x0CF5, old); }
};
}

extern "C" {

/* glTexImage2D: 1 if the texture was uploaded enlarged here */
int texscale_image(uint32_t tex, uint32_t t, uint32_t l, uint32_t f, uint32_t w, uint32_t h, uint32_t b, uint32_t ff, uint32_t ty, const void *px) {
    int s = setting();
    if (s < 2 || t != 0x0DE1 || !tex) return 0;   // GL_TEXTURE_2D
    int use;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (l == 0) {
            bool ok = px && w >= 2 && h >= 2 && w * s <= 4096 && h * s <= 4096;
            factor_of[tex] = ok ? s : 1;
        }
        auto it = factor_of.find(tex);
        use = it == factor_of.end() ? 1 : it->second;
    }
    if (use < 2 || !px) return 0;
    (void)f; (void)b;
    std::vector<uint32_t> argb;
    if (!to_argb(ff, ty, w, h, (const uint8_t *)px, argb)) {
        if (l == 0) { std::lock_guard<std::mutex> lk(mu); factor_of[tex] = 1; }
        return 0;
    }
    std::vector<uint8_t> rgba = enlarge(argb, w, h, use);
    static void (*teximg)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
    if (!teximg) teximg = (void (*)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *))platform_gl_proc("glTexImage2D");
    Unpack u;
    teximg(t, (int)l, 0x1908, (int)(w * use), (int)(h * use), 0, 0x1908, 0x1401, rgba.data());
    return 1;
}

/* glTexSubImage2D on an enlarged texture: the piece enlarged and placed to match; 0 to pass it through */
int texscale_sub(uint32_t tex, uint32_t t, uint32_t l, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t ff, uint32_t ty, const void *px) {
    if (setting() < 2 || t != 0x0DE1 || !px) return 0;
    int use;
    {
        std::lock_guard<std::mutex> lk(mu);
        auto it = factor_of.find(tex);
        use = it == factor_of.end() ? 1 : it->second;
    }
    if (use < 2) return 0;
    std::vector<uint32_t> argb;
    if (!to_argb(ff, ty, w, h, (const uint8_t *)px, argb)) return 0;
    std::vector<uint8_t> rgba = enlarge(argb, w, h, use);
    static void (*sub)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
    if (!sub) sub = (void (*)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *))platform_gl_proc("glTexSubImage2D");
    Unpack u;
    sub(t, (int)l, (int)(x * use), (int)(y * use), (int)(w * use), (int)(h * use), 0x1908, 0x1401, rgba.data());
    return 1;
}

void texscale_forget(uint32_t tex) { std::lock_guard<std::mutex> lk(mu); factor_of.erase(tex); }

}
