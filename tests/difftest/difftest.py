#!/usr/bin/env python3
"""PocketKiln differential tester.

Takes real instructions from a game executable, runs each one on random CPU/memory states
through (a) the PocketKiln recompiler + C compiler and (b) the Unicorn x86 emulator, and
reports any difference in registers, flags, vector registers or memory.

usage: difftest.py <game.exe> <functions.tsv> <workdir> [--per-kind N] [--states N] [--filter mnem,mnem]
"""
import argparse, os, random, struct, subprocess, sys
from collections import defaultdict

import capstone
from capstone import x86 as cx
import pefile
import unicorn
from unicorn import x86_const as ux

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))

SKIP = set("""jmp call ret retf iret iretd int int1 int3 into hlt ud2 loop loope loopne jecxz jcxz
in out ins insb insw insd outs outsb outsw outsd cli sti lds les lfs lgs lss bound enter
cpuid rdtsc pushfd popfd pushf popf sldt str lar lsl verr verw arpl daa das aaa aas aam aad salc
xlatb wait fwait sysenter syscall leave nop""".split())
X87_PREFIXES = ("f",)
CF, PF, AF, ZF, SF, OF = 0x1, 0x4, 0x10, 0x40, 0x80, 0x800
ALL = CF | PF | ZF | SF | OF

GPR = [ux.UC_X86_REG_EAX, ux.UC_X86_REG_ECX, ux.UC_X86_REG_EDX, ux.UC_X86_REG_EBX,
       ux.UC_X86_REG_ESP, ux.UC_X86_REG_EBP, ux.UC_X86_REG_ESI, ux.UC_X86_REG_EDI]
CS_GPR = {cx.X86_REG_EAX: 0, cx.X86_REG_ECX: 1, cx.X86_REG_EDX: 2, cx.X86_REG_EBX: 3,
          cx.X86_REG_ESP: 4, cx.X86_REG_EBP: 5, cx.X86_REG_ESI: 6, cx.X86_REG_EDI: 7}
CODE = 0x70000000


def flag_mask(mn, count):
    """flags whose value is architecturally defined after the instruction"""
    if mn in ("mul", "imul"):
        return CF | OF
    if mn in ("div", "idiv"):
        return 0
    if mn in ("bt", "bts", "btr", "btc"):
        return CF
    if mn in ("bsf", "bsr"):
        return ZF
    if mn in ("shl", "sal", "shr", "sar", "shld", "shrd"):
        if count is None or count == 0:
            return ALL
        return (CF | PF | ZF | SF) | (OF if count == 1 else 0)
    if mn in ("rol", "ror", "rcl", "rcr"):
        if count == 0:
            return ALL
        return CF | (OF if count == 1 else 0)
    return ALL


X87_PRE = bytes.fromhex("dbe3" "dd0500000010" "dd0508000010")      # fninit; fld [10000000]; fld [10000008]
X87_POST = bytes.fromhex("dfe0" "dd1510000010" "d9c9" "dd1518000010")  # fnstsw ax; fst [..10]; fxch; fst [..18]
X87_SKIP = set("fnstenv fldenv fnsave frstor fxsave fxrstor fstenv fsave fninit fnclex fincstp fdecstp ffree ffreep fxtract".split())


def collect(exe, ftsv, per_kind, flt, x87=False):
    pe = pefile.PE(exe, fast_load=True)
    base = pe.OPTIONAL_HEADER.ImageBase
    img = pe.get_memory_mapped_image()
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    md.detail = True
    kinds = defaultdict(list)
    for line in open(ftsv):
        if line.startswith("start"):
            continue
        parts = line.split()
        start, size = int(parts[0], 16), int(parts[1])
        if size <= 0 or size > 20000:
            continue
        for ins in md.disasm(img[start - base:start - base + size], start):
            mn = ins.mnemonic
            is_x87 = mn.startswith(X87_PREFIXES) and ins.bytes[0] in range(0xD8, 0xE0)
            if x87 != is_x87 or mn in X87_SKIP:
                continue
            if mn in SKIP or mn.startswith("j") or mn.startswith("rep") and "ret" in mn:
                continue
            if any(op.type == cx.X86_OP_MEM and op.mem.base != 0 and op.mem.base == op.mem.index for op in ins.operands):
                continue
            if any(op.type == cx.X86_OP_REG and cx.X86_REG_CS <= op.reg <= cx.X86_REG_SS for op in ins.operands):
                continue
            if any(op.type == cx.X86_OP_MEM and op.mem.segment not in (0, cx.X86_REG_DS, cx.X86_REG_SS, cx.X86_REG_ES)
                   for op in ins.operands):
                continue
            if flt and mn not in flt:
                continue
            key = (ins.prefix[0], mn, tuple((op.type, op.size) for op in ins.operands))
            if len(kinds[key]) < per_kind:
                kinds[key].append((ins.address, bytes(ins.bytes), ins))
    return kinds


def float_page(rng):
    vals = []
    for _ in range(1024):
        r = rng.random()
        v = rng.uniform(-1000, 1000) if r < 0.6 else float(rng.randrange(-50, 50)) if r < 0.85 else rng.uniform(-1, 1)
        vals.append(struct.pack("<f", v))
    return b"".join(vals)


def make_state(rng, ins, x87=False):
    regs = [rng.getrandbits(32) for _ in range(8)]
    regs[4] = 0x30000800
    mn = ins.mnemonic
    pages = set([0x30000000])
    # memory operands: point base registers into a scratch area
    for op in ins.operands:
        if op.type == cx.X86_OP_MEM:
            b, i = op.mem.base, op.mem.index
            if b in CS_GPR and b != cx.X86_REG_ESP:
                regs[CS_GPR[b]] = 0x20000000 + rng.randrange(0, 0x8000)
            if i in CS_GPR:
                regs[CS_GPR[i]] = rng.randrange(0, 64)
    if mn.startswith(("movs", "stos", "lods", "scas", "cmps", "rep")) or ins.prefix[0]:
        regs[6] = 0x21000000 + rng.randrange(0, 0x100)
        regs[7] = 0x22000000 + rng.randrange(0, 0x100)
        regs[1] = rng.randrange(0, 12)
    # shift / rotate counts in cl: keep a mix of 0, 1 and larger
    count = None
    if mn in ("shl", "sal", "shr", "sar", "rol", "ror", "rcl", "rcr", "shld", "shrd"):
        last = ins.operands[-1]
        if last.type == cx.X86_OP_IMM:
            count = last.imm & 31
        else:
            regs[1] = (regs[1] & ~0xFF) | rng.choice([0, 1, 1, 2, 3, 7, 8, 15, 16, 31, rng.randrange(256)])
            count = regs[1] & 31
        if len(ins.operands) == 1:
            count = 1
    if mn in ("div", "idiv") and rng.random() < 0.8:
        # keep most divisions valid: small edx
        regs[2] = rng.randrange(0, 4)
    # pages touched by memory operands
    for op in ins.operands:
        if op.type == cx.X86_OP_MEM:
            ea = op.mem.disp & 0xFFFFFFFF
            if op.mem.base in CS_GPR:
                ea += regs[CS_GPR[op.mem.base]]
            if op.mem.index in CS_GPR:
                ea += regs[CS_GPR[op.mem.index]] * op.mem.scale
            ea &= 0xFFFFFFFF
            for a in (ea, ea + 16, ea - 8):
                pages.add(a & ~0xFFF)
    if mn.startswith(("movs", "stos", "lods", "scas", "cmps")) or ins.prefix[0]:
        for r in (6, 7):
            pages.add(regs[r] & ~0xFFF)
            pages.add((regs[r] + 64) & ~0xFFF)
            pages.add((regs[r] - 64) & ~0xFFF)
    for a in list(pages):
        if a < 0x10000 or CODE <= a < CODE + 0x1000:
            pages.discard(a)
    ef = 0x2 | (rng.getrandbits(12) & (CF | PF | AF | ZF | SF | OF))
    xmm = [rng.getrandbits(128) for _ in range(8)]
    mm = [rng.getrandbits(64) for _ in range(8)]
    if x87:
        pages.add(0x10000000)
    pagedata = {a: (float_page(rng) if x87 else bytes(rng.getrandbits(8) for _ in range(4096))) for a in sorted(pages)}
    if x87:
        d = bytearray(pagedata[0x10000000])
        d[0:16] = struct.pack("<dd", rng.uniform(-100, 100), rng.choice([rng.uniform(-100, 100), 0.5, 2.0, 10.0, -3.0]))
        pagedata[0x10000000] = bytes(d)
    return regs, ef, xmm, mm, pagedata, count


def run_unicorn(code, st):
    regs, ef, xmm, mm, pages, _ = st
    uc = unicorn.Uc(unicorn.UC_ARCH_X86, unicorn.UC_MODE_32)
    uc.mem_map(CODE, 0x1000)
    uc.mem_write(CODE, code)
    for a, d in pages.items():
        uc.mem_map(a, 0x1000)
        uc.mem_write(a, d)
    for r, v in zip(GPR, regs):
        uc.reg_write(r, v)
    uc.reg_write(ux.UC_X86_REG_EFLAGS, ef)
    uc.reg_write(ux.UC_X86_REG_MXCSR, 0x1F80)
    for k in range(8):
        uc.reg_write(ux.UC_X86_REG_FP0 + k, (mm[k], 0xFFFF))
    for k in range(8):
        uc.reg_write(ux.UC_X86_REG_XMM0 + k, xmm[k])
    status = 0
    try:
        uc.emu_start(CODE, CODE + len(code))
    except unicorn.UcError:
        status = 1
    out_regs = [uc.reg_read(r) for r in GPR]
    out_ef = uc.reg_read(ux.UC_X86_REG_EFLAGS)
    out_xmm = [uc.reg_read(ux.UC_X86_REG_XMM0 + k) for k in range(8)]
    out_pages = {a: bytes(uc.mem_read(a, 0x1000)) for a in pages}
    return out_regs, out_ef, out_xmm, out_pages, status


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("exe"); ap.add_argument("ftsv"); ap.add_argument("work")
    ap.add_argument("--per-kind", type=int, default=2)
    ap.add_argument("--states", type=int, default=4)
    ap.add_argument("--filter", default="")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--x87", action="store_true")
    ap.add_argument("--arm64", action="store_true")
    ap.add_argument("--zydis-arm64", default="/tmp/zy-arm64")
    a = ap.parse_args()
    os.makedirs(a.work, exist_ok=True)
    rng = random.Random(a.seed)
    flt = set(a.filter.split(",")) if a.filter else None
    kinds = collect(a.exe, a.ftsv, a.per_kind, flt, a.x87)
    tests = []
    for key, samples in sorted(kinds.items(), key=lambda kv: kv[0][1]):
        for va, code, ins in samples:
            for _ in range(a.states):
                full = X87_PRE + code + X87_POST if a.x87 else code
                tests.append((va, full, ins, make_state(rng, ins, a.x87)))
    print(f"{len(kinds)} instruction kinds, {len(tests)} tests", file=sys.stderr)

    # 1. recompile snippets
    with open(os.path.join(a.work, "snippets.txt"), "w") as f:
        for i, (va, code, ins, st) in enumerate(tests):
            f.write(f"t{i} {va:x} {code.hex()}\n")
    recomp = os.path.join(ROOT, "build-host", "kiln-recomp")
    subprocess.run([recomp, "--snippets", os.path.join(a.work, "snippets.txt"), os.path.join(a.work, "snippets.c")], check=True)
    with open(os.path.join(a.work, "table.c"), "w") as f:
        f.write('#include "kiln_rt.h"\n')
        for i in range(len(tests)):
            f.write(f"void t{i}(KCpu*);\n")
        f.write(f"const int kiln_ntests={len(tests)};\nvoid (*const kiln_tests[])(KCpu*)={{" + ",".join(f"t{i}" for i in range(len(tests))) + "};\n")
    rt = os.path.join(ROOT, "kiln", "runtime")
    zy = os.path.join(ROOT, "third_party", "zydis")
    exe = os.path.join(a.work, "harness")
    # --arm64: build the harness as ARM64 code (same compiler flags as the Android game library) and run it
    # under qemu-aarch64, to catch translations that only go wrong on ARM. Needs --zydis-arm64 <build dir>.
    zylib = a.zydis_arm64 if a.arm64 else os.path.join(ROOT, "build-host", "zydis")
    target = ["--target=aarch64-linux-gnu", "-static"] if a.arm64 else []
    cmd = ["clang++"] + target + ["-O2" if a.arm64 else "-O1", "-w", "-I" + rt, "-I" + os.path.join(zy, "include"), "-I" + os.path.join(zy, "dependencies", "zycore", "include"),
           "-I" + zylib, "-I" + os.path.join(zylib, "zycore"),
           "-x", "c", os.path.join(a.work, "snippets.c"), os.path.join(a.work, "table.c"), os.path.join(HERE, "harness.c"),
           "-x", "c++", os.path.join(rt, "rt_cpu.cpp"), os.path.join(rt, "rt_vec.cpp"),
           "-x", "none", os.path.join(zylib, "libZydis.a"), os.path.join(zylib, "zycore", "libZycore.a"),
           "-o", exe]
    subprocess.run(cmd, check=True)

    # 2. states in / run harness
    with open(os.path.join(a.work, "in.bin"), "wb") as f:
        for va, code, ins, (regs, ef, xmm, mm, pages, cnt) in tests:
            f.write(struct.pack("<8I", *regs) + struct.pack("<II", ef, 0))
            for x in xmm:
                f.write(x.to_bytes(16, "little"))
            f.write(struct.pack("<8Q", *mm))
            f.write(struct.pack("<I", len(pages)))
            for addr, d in pages.items():
                f.write(struct.pack("<I", addr) + d)
    subprocess.run((["qemu-aarch64"] if a.arm64 else []) + [exe, os.path.join(a.work, "in.bin"), os.path.join(a.work, "out.bin")], check=True)

    # 3. compare
    fails = defaultdict(list)
    data = open(os.path.join(a.work, "out.bin"), "rb").read()
    off = 0
    for i, (va, code, ins, st) in enumerate(tests):
        regs = struct.unpack_from("<8I", data, off); off += 32
        ef, df = struct.unpack_from("<II", data, off); off += 8
        xmm = [int.from_bytes(data[off + 16 * k: off + 16 * k + 16], "little") for k in range(8)]; off += 128
        off += 64
        (np_,) = struct.unpack_from("<I", data, off); off += 4
        pages = {}
        for _ in range(np_):
            (addr,) = struct.unpack_from("<I", data, off); off += 4
            pages[addr] = data[off:off + 4096]; off += 4096
        (status,) = struct.unpack_from("<I", data, off); off += 4
        u_regs, u_ef, u_xmm, u_pages, u_status = run_unicorn(code, st)
        name = f"{ins.mnemonic} {ins.op_str}"
        if status == 3:
            continue  # branch out (not tested)
        if status == 2:
            fails[ins.mnemonic].append(f"{name}: unimplemented")
            continue
        if u_status or status:
            if bool(u_status) != bool(status):
                fails[ins.mnemonic].append(f"{name}: fault mismatch (unicorn {u_status}, kiln {status})")
            continue
        problems = []
        if a.x87:
            if (regs[0] ^ u_regs[0]) & 0x4500:
                problems.append(f"fsw cc {regs[0] & 0x4500:04x}!={u_regs[0] & 0x4500:04x}")
            for addr in pages:
                p1, p2 = pages[addr], u_pages[addr]
                if p1 == p2:
                    continue
                for j in range(0, 4096, 4):
                    if p1[j:j + 4] == p2[j:j + 4]:
                        continue
                    # try as double (aligned to the scratch slots) then float then int
                    ok = False
                    for size, fmt_, tol in ((8, "<d", 1e-9), (4, "<f", 1e-5)):
                        jj = j - (j % size) if size == 8 else j
                        x, y = struct.unpack_from(fmt_, p1, jj)[0], struct.unpack_from(fmt_, p2, jj)[0]
                        if x == y or (x == x and y == y and abs(x - y) <= tol * max(1.0, abs(x), abs(y))) or (x != x and y != y):
                            ok = True
                            break
                    if not ok and addr == 0x10000000 and j >= 0x10:
                        y = struct.unpack_from("<d", p2, j - j % 8)[0]
                        if y != y:
                            ok = True  # reference read an empty FPU slot (stack popped below our epilogue)
                    if not ok:
                        d1 = struct.unpack_from("<d", p1, j - j % 8)[0]
                        d2 = struct.unpack_from("<d", p2, j - j % 8)[0]
                        problems.append(f"mem {addr + j:08x} kiln={d1:.10g} ref={d2:.10g} raw {p1[j:j+4].hex()}/{p2[j:j+4].hex()}")
                        break
            if problems:
                fails[ins.mnemonic].append(f"{name} @{va:08x}: " + ", ".join(problems[:3]))
            continue
        for k in range(8):
            if regs[k] != u_regs[k]:
                problems.append(f"r{k} {regs[k]:08x}!={u_regs[k]:08x}")
        m = flag_mask(ins.mnemonic, st[5])
        if (ef ^ u_ef) & m:
            problems.append(f"flags {ef & m:03x}!={u_ef & m:03x} (mask {m:03x})")
        for k in range(8):
            if xmm[k] != u_xmm[k]:
                problems.append(f"xmm{k}")
        for addr in pages:
            if pages[addr] != u_pages[addr]:
                diff = next(j for j in range(4096) if pages[addr][j] != u_pages[addr][j])
                problems.append(f"mem {addr + diff:08x}")
        if problems:
            fails[ins.mnemonic].append(f"{name} @{va:08x}: " + ", ".join(problems[:4]))
    total_fail = sum(len(v) for v in fails.values())
    print(f"\n{len(tests)} tests, {total_fail} failures in {len(fails)} mnemonics")
    for mn in sorted(fails):
        print(f"  {mn}: {len(fails[mn])}")
        for msg in fails[mn][:3]:
            print("     ", msg)


if __name__ == "__main__":
    main()
