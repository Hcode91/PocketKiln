/* PocketKiln - loading a DOS program into real-mode memory, as DOS does: an .EXE (MZ) after its PSP with its
 * relocations added, a .COM at PSP:0100. The recompiler (to know where code is) and the runtime (to run it) both load
 * with this, so the addresses agree.
 * SPDX-License-Identifier: MIT */
#ifndef K16_DOSLOAD_H
#define K16_DOSLOAD_H

#include <stdint.h>
#include <string.h>

typedef struct K16Load {
    uint16_t cs, ip, ss, sp;
    uint32_t paras;   /* the memory the program takes, from its PSP, in paragraphs (16 bytes) */
    const char* err;
} K16Load;

/* mem: the real-mode address space (at least 0x110000 bytes). psp: the segment of the program's PSP. */
static inline K16Load k16_dos_load(uint8_t* mem, const uint8_t* file, uint32_t size, uint16_t psp, int is_com) {
    K16Load r;
    memset(&r, 0, sizeof r);
    uint32_t at = (uint32_t)psp * 16;
    memset(mem + at, 0, 256);
    mem[at] = 0xCD; mem[at + 1] = 0x20;   /* the PSP: INT 20h at its start, the top of memory at 2 */
    mem[at + 2] = 0x00; mem[at + 3] = 0xA0;
    if (!is_com && size >= 0x1C && file[0] == 'M' && file[1] == 'Z') {
        uint32_t last = file[2] | file[3] << 8, pages = file[4] | file[5] << 8, nrel = file[6] | file[7] << 8;
        uint32_t hdr = (uint32_t)(file[8] | file[9] << 8) * 16, minalloc = file[0xA] | file[0xB] << 8;
        uint32_t end = pages * 512 - (last ? 512 - last : 0);
        if (end > size) end = size;
        if (hdr > end) { r.err = "the program's header is damaged"; return r; }
        uint32_t img = end - hdr;
        uint16_t load = (uint16_t)(psp + 0x10);
        if ((uint32_t)load * 16 + img > 0xA0000) { r.err = "the program doesn't fit in 640 KB"; return r; }
        memcpy(mem + (uint32_t)load * 16, file + hdr, img);
        uint32_t rel = file[0x18] | file[0x19] << 8;
        for (uint32_t i = 0; i < nrel; ++i) {
            uint32_t p = rel + 4 * i;
            if (p + 4 > size) { r.err = "the program's relocations are damaged"; return r; }
            uint32_t off = file[p] | file[p + 1] << 8, seg = file[p + 2] | file[p + 3] << 8;
            uint32_t a = (uint32_t)(load + seg) * 16 + off;
            uint16_t v = (uint16_t)(mem[a] | mem[a + 1] << 8);
            v = (uint16_t)(v + load);
            mem[a] = (uint8_t)v; mem[a + 1] = (uint8_t)(v >> 8);
        }
        r.cs = (uint16_t)(load + (file[0x16] | file[0x17] << 8));
        r.ip = (uint16_t)(file[0x14] | file[0x15] << 8);
        r.ss = (uint16_t)(load + (file[0xE] | file[0xF] << 8));
        r.sp = (uint16_t)(file[0x10] | file[0x11] << 8);
        r.paras = 0x10 + (img + 15) / 16 + minalloc;
    } else {
        if (size > 0xFF00) { r.err = "the .COM program is too big"; return r; }
        memcpy(mem + at + 0x100, file, size);
        r.cs = r.ss = psp;
        r.ip = 0x100;
        r.sp = 0xFFFE;
        r.paras = 0x1000;
    }
    return r;
}

#endif
