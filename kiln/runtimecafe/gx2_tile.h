// How the Wii U's graphics memory lays out images: 8x8 tiles, and for most images those tiles spread over the chip's two
// pipes and four banks. tile_offset gives the byte offset of one element (a pixel, or a 4x4 block of a compressed image).
#pragma once
#include <cstdint>
static inline uint32_t gx2_pixel(uint32_t x, uint32_t y, int bpp, bool depth) {
    uint32_t a = x & 1, b = x >> 1 & 1, c = x >> 2 & 1, d = y & 1, e = y >> 1 & 1, f = y >> 2 & 1;
    if (depth) return a | d << 1 | b << 2 | e << 3 | c << 4 | f << 5;
    switch (bpp) {
    case 8: return a | b << 1 | c << 2 | e << 3 | d << 4 | f << 5;
    case 16: return a | b << 1 | c << 2 | d << 3 | e << 4 | f << 5;
    case 64: return a | d << 1 | b << 2 | c << 3 | e << 4 | f << 5;
    case 128: return d | a << 1 | b << 2 | c << 3 | e << 4 | f << 5;
    default: return a | b << 1 | d << 2 | c << 3 | e << 4 | f << 5;
    }
}
static inline uint32_t gx2_tile_offset(uint32_t x, uint32_t y, uint32_t slice, int bpp, uint32_t pitch, uint32_t height, uint32_t mode, uint32_t swizzle, bool depth) {
    if (mode == 0 || mode == 1 || mode == 16) return (y * pitch + x + slice * pitch * height) * (uint32_t)bpp / 8;
    uint32_t thick = mode == 3 || mode == 7 || mode == 11 || mode == 13 || mode == 15 ? 4 : 1;
    uint32_t px = gx2_pixel(x, y, bpp, depth) + (thick > 1 ? (slice & 3) << 6 : 0);
    uint32_t in = px * (uint32_t)bpp / 8, sb = pitch * height * thick * (uint32_t)bpp / 8, so = sb * (slice / thick);
    if (mode <= 3) return in + so + (x / 8 + pitch / 8 * (y / 8)) * 8 * thick * (uint32_t)bpp;
    uint32_t pipe = (x >> 3 ^ y >> 3) & 1, bank = ((y >> 5 ^ x >> 3) & 1) | ((y >> 4 ^ x >> 4) & 1) << 1;
    uint32_t bp = pipe + 2 * bank, rot = mode >= 12 ? 1 : 2;
    bp = (bp ^ ((swizzle >> 8 & 7) + slice / thick * rot)) & 7;
    uint32_t mw = 32, mh = 16;
    if (mode == 5 || mode == 9) { mw = 16; mh = 32; }
    if (mode == 6 || mode == 10) { mw = 8; mh = 64; }
    uint32_t macro = (thick * (uint32_t)bpp * mw * mh / 8) * (x / mw + pitch / mw * (y / mh));
    uint32_t t = in + ((macro + so) >> 3);
    return (bp >> 1) << 9 | (bp & 1) << 8 | (t & 255) | (t & ~255u) << 3;
}
