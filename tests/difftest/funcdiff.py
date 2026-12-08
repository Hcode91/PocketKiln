#!/usr/bin/env python3
"""PocketKiln function-level differential tester.

Picks whole leaf functions from the game (no calls, no indirect jumps), runs each on random inputs through
(a) the real recompiler output (kiln-recomp --funcs, the same code the game build uses) and
(b) the Unicorn x86 emulator, and compares registers, the x87 stack and all memory touched.
This covers what the single-instruction tester can't: branches reading flags set earlier, loops,
and x87 stack state carried across blocks.

Memory is mapped lazily: the first touch of any page gives it deterministic pseudo-random contents
(mostly small floats, so float code takes realistic paths), and kiln gets exactly the same pages.

usage: funcdiff.py <game.exe> <functions.tsv> <workdir> [--count N] [--states N] [--arm64] [--only VA,VA]
"""
import argparse, os, random, struct, subprocess, sys

import capstone
from capstone import x86 as cx
import pefile
import unicorn
from unicorn import x86_const as ux

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
GPR = [ux.UC_X86_REG_EAX, ux.UC_X86_REG_ECX, ux.UC_X86_REG_EDX, ux.UC_X86_REG_EBX,
       ux.UC_X86_REG_ESP, ux.UC_X86_REG_EBP, ux.UC_X86_REG_ESI, ux.UC_X86_REG_EDI]
RNAMES = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]
STACK_TOP = 0x30010000
RET_SENTINEL = 0x7FFF0000
IMG = [None, 0]
FULL = [False]
FCW = 0x27F  # 53-bit precision, round to nearest (what kiln's double-based x87 models)


def pick_functions(exe, ftsv, count, only, rng, full=False):
    pe = pefile.PE(exe, fast_load=True)
    base = pe.OPTIONAL_HEADER.ImageBase
    img = pe.get_memory_mapped_image()
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    md.detail = True
    cands = []
    for line in open(ftsv):
        if line.startswith("start"):
            continue
        p = line.split()
        start, size = int(p[0], 16), int(p[1])
        if only and start not in only:
            continue
        if size < 8 or size > (6000 if full else 1500):
            continue
        ok, has_float = True, False
        insns = list(md.disasm(img[start - base:start - base + size], start))
        if not insns or sum(i.size for i in insns) != size or (insns[-1].mnemonic != "ret" and not full):
            continue
        for i in insns:
            m = i.mnemonic
            if m in ("int3", "int", "hlt", "ud2", "cpuid", "rdtsc", "in", "out", "lock"):
                ok = False; break
            if not full:
                if m == "call" or m.startswith(("loop", "rep", "lods", "stos", "movs", "cmps", "scas")):
                    ok = False; break
                if m == "jmp" and i.operands[0].type != cx.X86_OP_IMM:
                    ok = False; break
                if (m == "jmp" or m.startswith("j")) and i.operands[0].type == cx.X86_OP_IMM and not (start <= i.operands[0].imm < start + size):
                    ok = False; break
            if any(op.type == cx.X86_OP_MEM and op.mem.segment not in (0, cx.X86_REG_DS, cx.X86_REG_SS) for op in i.operands):
                ok = False; break
            if m in ("fnstenv", "fldenv", "fnsave", "frstor", "fxsave", "fxrstor", "fldcw", "fnstcw", "ldmxcsr", "stmxcsr"):
                ok = False; break
            if i.bytes[0] in range(0xD8, 0xE0) or "ss" in m or "sd" in m or "ps" in m:
                has_float = True
        if ok and (has_float or only):
            cands.append((start, size, bytes(img[start - base:start - base + size])))
    rng.shuffle(cands)
    return (cands[:count] if not only else cands), img, base


def page_bytes(addr, seed):
    r = random.Random((addr * 2654435761 + seed) & 0xFFFFFFFF)
    out = bytearray()
    for _ in range(1024):
        x = r.random()
        if x < 0.55:
            v = struct.pack("<f", r.uniform(-500, 500))
        elif x < 0.75:
            v = struct.pack("<f", float(r.randrange(-20, 20)))
        elif x < 0.9:
            v = struct.pack("<f", r.uniform(-1, 1))
        else:
            v = struct.pack("<I", r.randrange(0, 64))
        out += v
    return bytes(out)


def x80(m_e):
    mant, exp = m_e
    sign = -1.0 if exp & 0x8000 else 1.0
    e = exp & 0x7FFF
    if e == 0 and mant == 0:
        return 0.0 * sign
    if e == 0x7FFF:
        return float("nan") if mant & 0x7FFFFFFFFFFFFFFF else sign * float("inf")
    try:
        return sign * (mant / float(1 << 63)) * 2.0 ** (e - 16383)
    except OverflowError:
        return sign * float("inf")


def run_unicorn(va, code, regs, seed):
    uc = unicorn.Uc(unicorn.UC_ARCH_X86, unicorn.UC_MODE_32)
    cpage = va & ~0xFFF
    clen = ((va + len(code) + 0xFFF) & ~0xFFF) - cpage
    uc.mem_map(cpage, clen)
    if FULL[0]:
        uc.mem_write(cpage, bytes(IMG[0][cpage - IMG[1]:cpage - IMG[1] + clen]))
    else:
        uc.mem_write(va, code)
    uc.mem_map(RET_SENTINEL, 0x1000)
    pages = {}

    img, base = IMG
    def map_page(a, fetch=False):
        a &= ~0xFFF
        if a in pages or cpage <= a < cpage + clen or a == RET_SENTINEL:
            return False
        if a < 0x10000 or a > 0xFFFFE000 or len(pages) > (400 if FULL[0] else 48):
            return False
        in_img = FULL[0] and base <= a < base + len(img)
        if fetch and not in_img:
            return False
        d = bytes(img[a - base:a - base + 0x1000]).ljust(0x1000, b"\0") if in_img else page_bytes(a, seed)
        uc.mem_map(a, 0x1000)
        uc.mem_write(a, d)
        pages[a] = d
        return True

    def on_unmapped(uc_, access, addr, size, value, user):
        ok = map_page(addr, access == unicorn.UC_MEM_FETCH_UNMAPPED)
        if ok and (addr & 0xFFF) + size > 0x1000:
            map_page(addr + size)
        return ok

    uc.hook_add(unicorn.UC_HOOK_MEM_UNMAPPED, on_unmapped)
    # stack: return address + some arguments
    for a in range(STACK_TOP - 0x2000, STACK_TOP + 0x1000, 0x1000):
        map_page(a)
    sp = regs[4]
    uc.mem_write(sp, struct.pack("<I", RET_SENTINEL))
    stack_page = sp & ~0xFFF
    d = bytearray(pages[stack_page]); o = sp - stack_page
    d[o:o + 4] = struct.pack("<I", RET_SENTINEL); pages[stack_page] = bytes(d)
    for r, v in zip(GPR, regs):
        uc.reg_write(r, v)
    uc.reg_write(ux.UC_X86_REG_FPCW, FCW)
    uc.reg_write(ux.UC_X86_REG_MXCSR, 0x1F80)
    status = 0
    try:
        uc.emu_start(va, RET_SENTINEL, count=400000 if FULL[0] else 50000)
        if uc.reg_read(ux.UC_X86_REG_EIP) != RET_SENTINEL:
            status = 4  # ran too long
    except unicorn.UcError:
        status = 1
    out_regs = [uc.reg_read(r) for r in GPR]
    top = (uc.reg_read(ux.UC_X86_REG_FPSW) >> 11) & 7
    depth = (8 - top) & 7
    st = [x80(uc.reg_read(ux.UC_X86_REG_FP0 + ((top + k) & 7))) for k in range(8)]
    if FULL[0]:
        for a in range(cpage, cpage + clen, 0x1000):
            pages[a] = bytes(IMG[0][a - IMG[1]:a - IMG[1] + 0x1000]).ljust(0x1000, b"\0")
    final = {a: bytes(uc.mem_read(a, 0x1000)) for a in pages}
    return pages, out_regs, status, depth, st, final


def close(x, y, tol=1e-6):
    if x == y or (x != x and y != y):
        return True
    return x == x and y == y and abs(x - y) <= tol * max(1.0, abs(x), abs(y))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("exe"); ap.add_argument("ftsv"); ap.add_argument("work")
    ap.add_argument("--count", type=int, default=300)
    ap.add_argument("--states", type=int, default=3)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--only", default="")
    ap.add_argument("--arm64", action="store_true")
    ap.add_argument("--fcw", default="0x27F", help="x87 control word for the run (0x7F = single precision, as under Direct3D 9)")
    ap.add_argument("--full", action="store_true", help="test non-leaf functions too, linked against the full game library")
    ap.add_argument("--gamelib", default="/home/claude/kout/obj/libgame.a")
    ap.add_argument("--zydis-arm64", default="/tmp/zy-arm64")
    a = ap.parse_args()
    global FCW
    FCW = int(a.fcw, 16)
    os.makedirs(a.work, exist_ok=True)
    rng = random.Random(a.seed)
    only = set(int(x, 16) for x in a.only.split(",") if x)
    funcs, IMG[0], IMG[1] = pick_functions(a.exe, a.ftsv, a.count, only, rng, a.full)
    FULL[0] = a.full
    print(f"{len(funcs)} leaf functions", file=sys.stderr)

    with open(os.path.join(a.work, "list.txt"), "w") as f:
        for va, _, _ in funcs:
            f.write(f"{va:x}\n")
    recomp = os.path.join(ROOT, "build-host", "kiln-recomp")
    if not a.full:
        subprocess.run([recomp, "--funcs", a.exe, os.path.join(a.work, "list.txt"), os.path.join(a.work, "funcs.c")], check=True)

    tests = []
    for va, size, code in funcs:
        for s in range(a.states):
            regs = [rng.getrandbits(32) for _ in range(8)]
            regs[4] = STACK_TOP - 0x800
            regs[5] = rng.choice([regs[5], STACK_TOP - 0x400])
            # pointer-ish registers into mapped float data
            for k in (0, 1, 2, 3, 6, 7):
                if rng.random() < 0.6:
                    regs[k] = 0x20000000 + rng.randrange(0, 0x100000) * 4
            seed = rng.getrandbits(31)
            tests.append((va, code, regs, seed, run_unicorn(va, code, regs, seed)))

    with open(os.path.join(a.work, "table.c"), "w") as f:
        f.write('#include "kiln_rt.h"\n')
        for va, _, _ in funcs:
            f.write(f"void f_{va:08X}(KCpu*);\n")
        f.write(f"const int kiln_ntests={len(tests)};\nvoid (*const kiln_tests[])(KCpu*)={{" + ",".join(f"f_{t[0]:08X}" for t in tests) + "};\n")
    rt = os.path.join(ROOT, "kiln", "runtime")
    zy = os.path.join(ROOT, "third_party", "zydis")
    zylib = a.zydis_arm64 if a.arm64 else os.path.join(ROOT, "build-host", "zydis")
    target = ["--target=aarch64-linux-gnu", "-static"] if a.arm64 else []
    exe = os.path.join(a.work, "harness")
    subprocess.run(["clang++"] + target + ["-O2", "-w", "-I" + rt, "-I" + os.path.join(zy, "include"),
                    "-I" + os.path.join(zy, "dependencies", "zycore", "include"), "-I" + zylib, "-I" + os.path.join(zylib, "zycore"),
                    ] + (["-DKILN_FULL_GAME", "-DKILN_TRACE_FUNCS"] if a.full else []) + [
                    "-x", "c"] + ([] if a.full else [os.path.join(a.work, "funcs.c")]) + [os.path.join(a.work, "table.c"), os.path.join(HERE, "harness_func.c"),
                    "-x", "c++", os.path.join(rt, "rt_cpu.cpp"), os.path.join(rt, "rt_vec.cpp"),
                    "-x", "none"] + ([a.gamelib] if a.full else []) + [os.path.join(zylib, "libZydis.a"), os.path.join(zylib, "zycore", "libZycore.a"), "-o", exe], check=True)

    with open(os.path.join(a.work, "in.bin"), "wb") as f:
        for va, code, regs, seed, (pages, *_rest) in tests:
            f.write(struct.pack("<8I", *regs) + struct.pack("<II", FCW, len(pages)))
            for addr in sorted(pages):
                f.write(struct.pack("<I", addr) + pages[addr])
    subprocess.run((["qemu-aarch64"] if a.arm64 else []) + [exe, os.path.join(a.work, "in.bin"), os.path.join(a.work, "out.bin")], check=True)

    data = open(os.path.join(a.work, "out.bin"), "rb").read()
    off = 0
    fails, skipped, passed = [], 0, 0
    for va, code, regs, seed, (pages, u_regs, u_status, u_depth, u_st, u_final) in tests:
        k_regs = struct.unpack_from("<8I", data, off); off += 32
        (k_status, k_depth) = struct.unpack_from("<II", data, off); off += 8
        k_st = struct.unpack_from("<8d", data, off); off += 64
        k_final = {}
        for addr in sorted(pages):
            k_final[addr] = data[off:off + 4096]; off += 4096
        if k_status == 5 and not u_status:
            fails.append((va, [f"kiln ran too long (loop), unicorn returned"]))
            continue
        if u_status or k_status in (3, 5):
            skipped += 1
            continue
        probs = []
        if k_status:
            probs.append(f"kiln status {k_status}")
        for k in range(8):
            if k_regs[k] != u_regs[k] and k not in (1, 2):  # ecx/edx are scratch, still compared below
                probs.append(f"{RNAMES[k]} {k_regs[k]:08x}!={u_regs[k]:08x}")
        for k in (1, 2):
            if k_regs[k] != u_regs[k]:
                probs.append(f"{RNAMES[k]} {k_regs[k]:08x}!={u_regs[k]:08x}")
        if k_depth != u_depth:
            probs.append(f"x87 depth {k_depth}!={u_depth}")
        for k in range(min(k_depth, u_depth)):
            if not close(k_st[k], u_st[k]):
                probs.append(f"st{k} {k_st[k]:.9g}!={u_st[k]:.9g}")
        for addr in pages:
            p1, p2 = k_final[addr], u_final[addr]
            if p1 == p2:
                continue
            for j in range(0, 4096, 4):
                if p1[j:j + 4] == p2[j:j + 4]:
                    continue
                x, y = struct.unpack_from("<f", p1, j)[0], struct.unpack_from("<f", p2, j)[0]
                if close(x, y, 1e-5):
                    continue
                probs.append(f"mem {addr + j:08x} {p1[j:j+4].hex()}/{p2[j:j+4].hex()} ({x:.6g} vs {y:.6g})")
                break
        if probs:
            fails.append((va, probs))
        else:
            passed += 1
    byf = {}
    for va, p in fails:
        byf.setdefault(va, []).append(p)
    print(f"\n{passed} passed, {len(fails)} failed in {len(byf)} functions, {skipped} skipped (fault/left function)")
    for va, ps in sorted(byf.items()):
        print(f"  {va:08x}: " + "; ".join(ps[0][:4]))


if __name__ == "__main__":
    main()
