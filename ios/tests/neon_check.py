# Checks ios/runtime/neon.c against Unicorn's ARM (Cortex-A15) on random instructions of every Advanced SIMD group.
# usage: python3 neon_check.py [seed] [count per group]    (pip install unicorn)
import ctypes, random, struct, sys, collections
from unicorn import *
from unicorn.arm_const import *

import os
# build: clang -O1 -shared -fPIC -I ios/runtime ios/tests/neon_harness.c ios/runtime/neon.c -o ios/tests/libneon_harness.so
lib = ctypes.CDLL(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'libneon_harness.so'))
lib.init()
lib.mem.restype = ctypes.POINTER(ctypes.c_uint8)
HM = lib.mem()
DATA = 0x10000
CODE = 0x1000

def rnd_float_bits():
    k = random.random()
    if k < 0.15: return random.choice([0, 0x80000000, 0x3f800000, 0xbf800000])
    if k < 0.6:
        return struct.unpack('<I', struct.pack('<f', random.uniform(-1000, 1000)))[0]
    return struct.unpack('<I', struct.pack('<f', float(random.randint(-70000, 70000))))[0]

def fill(mode):
    d = []
    for i in range(32):
        if mode == 'f': d.append(rnd_float_bits() | (rnd_float_bits() << 32))
        else:
            k = random.random()
            if k < 0.1: d.append(random.choice([0, 0xffffffffffffffff, 0x8000000080000000, 0x7fff7fff7fff7fff, 0x8080808080808080]))
            else: d.append(random.getrandbits(64))
    return d

def gen(cls):
    w = 0
    if cls == 'same':
        w = 0xf2000000 | (random.getrandbits(1) << 24) | (random.getrandbits(1) << 22) | (random.getrandbits(2) << 20) | (random.getrandbits(4) << 16) | (random.getrandbits(4) << 12) | (random.getrandbits(4) << 8) | (random.getrandbits(4) << 4) | random.getrandbits(4)
    elif cls == 'imm':
        w = 0xf2800010 | (random.getrandbits(1) << 24) | (random.getrandbits(1) << 22) | (random.getrandbits(3) << 16) | (random.getrandbits(4) << 12) | (random.getrandbits(4) << 8) | (random.getrandbits(1) << 6) | (random.getrandbits(1) << 5) | random.getrandbits(4)
    elif cls == 'shift':
        imm6 = random.randint(8, 63); L = random.getrandbits(1)
        if L: imm6 = random.randint(0, 63)
        w = 0xf2800010 | (random.getrandbits(1) << 24) | (random.getrandbits(1) << 22) | (imm6 << 16) | (random.getrandbits(4) << 12) | (random.getrandbits(4) << 8) | (L << 7) | (random.getrandbits(1) << 6) | (random.getrandbits(1) << 5) | random.getrandbits(4)
    elif cls == 'diff':
        w = 0xf2800000 | (random.getrandbits(1) << 24) | (random.getrandbits(1) << 22) | (random.randint(0, 2) << 20) | (random.getrandbits(4) << 16) | (random.getrandbits(4) << 12) | (random.getrandbits(4) << 8) | (random.getrandbits(1) << 7) | (random.getrandbits(1) << 5) | random.getrandbits(4)
    elif cls == 'scalar':
        w = 0xf2800040 | (random.getrandbits(1) << 24) | (random.getrandbits(1) << 22) | (random.randint(1, 2) << 20) | (random.getrandbits(4) << 16) | (random.getrandbits(4) << 12) | (random.getrandbits(4) << 8) | (random.getrandbits(1) << 7) | (random.getrandbits(1) << 5) | random.getrandbits(4)
    elif cls == 'misc':
        w = 0xf3b00000 | (random.getrandbits(1) << 22) | (random.getrandbits(2) << 18) | (random.getrandbits(2) << 16) | (random.getrandbits(4) << 12) | (random.getrandbits(5) << 6) | (random.getrandbits(1) << 5) | random.getrandbits(4)
    elif cls == 'ext':
        w = 0xf2b00000 | (random.getrandbits(1) << 22) | (random.getrandbits(4) << 16) | (random.getrandbits(4) << 12) | (random.getrandbits(4) << 8) | (random.getrandbits(1) << 7) | (random.getrandbits(1) << 6) | (random.getrandbits(1) << 5) | random.getrandbits(4)
    elif cls == 'tbl':
        w = 0xf3b00800 | (random.getrandbits(1) << 22) | (random.getrandbits(4) << 16) | (random.getrandbits(4) << 12) | (random.getrandbits(2) << 8) | (random.getrandbits(1) << 7) | (random.getrandbits(1) << 6) | (random.getrandbits(1) << 5) | random.getrandbits(4)
    elif cls == 'dup':
        w = 0xf3b00c00 | (random.getrandbits(1) << 22) | (random.getrandbits(4) << 16) | (random.getrandbits(4) << 12) | (random.getrandbits(1) << 6) | (random.getrandbits(1) << 5) | random.getrandbits(4)
    elif cls == 'ldst':
        w = 0xf4000000 | (random.getrandbits(1) << 23) | (random.getrandbits(1) << 22) | (random.getrandbits(1) << 21) | (1 << 16) | (random.getrandbits(4) << 12) | (random.getrandbits(4) << 8) | (random.getrandbits(4) << 4) | random.choice([13, 15, 2])
        w &= ~0x30   # no alignment hints (they fault on misaligned addresses)
        w = (w & ~0x0040f000) | (random.randint(0, 24) << 12)   # D0-D24 so the list stays inside D31
    elif cls == 'core':
        if random.random() < 0.4:   # vdup
            w = 0xee800b10 | (random.getrandbits(1) << 22) | (random.getrandbits(1) << 21) | (random.getrandbits(4) << 16) | (random.randint(0, 12) << 12) | (random.getrandbits(1) << 7) | (random.getrandbits(1) << 5)
        else:
            w = 0xee000b10 | (random.getrandbits(1) << 23) | (random.getrandbits(2) << 21) | (random.getrandbits(1) << 20) | (random.getrandbits(4) << 16) | (random.randint(0, 12) << 12) | (random.getrandbits(1) << 7) | (random.getrandbits(2) << 5)
    return w

def mnem(w):
    return f'{w:08x}'

stats = collections.Counter(); bad = collections.defaultdict(list)
def test(cls, n, mode):
    for _ in range(n):
        w = gen(cls)
        if cls == 'diff' and (w >> 24) & 1 and ((w >> 8) & 0xf) in (9, 11, 13): continue
        d = fill(mode)
        r = [random.getrandbits(32) for _ in range(16)]
        r[1] = DATA + random.randint(0, 0x7000); r[2] = random.randint(0, 64); r[13] = 0x18000; r[15] = 0
        mem = bytes(random.getrandbits(8) for _ in range(0x8000)) if cls == 'ldst' else None
        fps = 0
        uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
        uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_A15)
        uc.mem_map(0, 0x40000)
        uc.reg_write(UC_ARM_REG_C1_C0_2, uc.reg_read(UC_ARM_REG_C1_C0_2) | (0xf << 20))
        uc.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
        uc.mem_write(CODE, struct.pack('<I', w))
        if mem: uc.mem_write(DATA, mem)
        for i in range(13): uc.reg_write(UC_ARM_REG_R0 + i, r[i])
        uc.reg_write(UC_ARM_REG_SP, r[13])
        for i in range(32): uc.reg_write(UC_ARM_REG_D0 + i, d[i])
        uc.reg_write(UC_ARM_REG_FPSCR, fps)
        try:
            uc.emu_start(CODE, CODE + 4, count=1)
        except UcError as e:
            stats[cls + ' undef'] += 1
            continue
        ur = [uc.reg_read(UC_ARM_REG_R0 + i) for i in range(13)] + [uc.reg_read(UC_ARM_REG_SP)]
        ud = [uc.reg_read(UC_ARM_REG_D0 + i) for i in range(32)]
        ufps = uc.reg_read(UC_ARM_REG_FPSCR)
        umem = bytes(uc.mem_read(DATA, 0x8000)) if mem else None
        # ours
        if mem: ctypes.memmove(ctypes.addressof(HM.contents) + DATA, mem, len(mem))
        cr = (ctypes.c_uint32 * 16)(*r); cd = (ctypes.c_uint64 * 32)(*d); cf = ctypes.c_uint32(fps)
        tr = lib.run(w, cr, cd, ctypes.byref(cf))
        ok = True; why = ''
        if tr: ok = False; why = 'trapped'
        else:
            for i in range(32):
                if cd[i] != ud[i]: ok = False; why = f'd{i} ours {cd[i]:016x} want {ud[i]:016x} (was {d[i]:016x})'; break
            if ok and list(cr)[:14] != ur: ok = False; why = f'core regs ours {[hex(x) for x in list(cr)[:14]]} want {[hex(x) for x in ur]}'
            if ok and (cf.value & (1 << 27)) != (ufps & (1 << 27)): ok = False; why = f'QC ours {cf.value >> 27 & 1} want {ufps >> 27 & 1}'
            if ok and mem:
                ours = bytes(ctypes.string_at(ctypes.addressof(HM.contents) + DATA, 0x8000))
                if ours != umem: ok = False; why = 'memory'
        stats[cls + (' ok' if ok else ' BAD')] += 1
        if not ok: bad[cls].append((w, why))

random.seed(int(sys.argv[1]) if len(sys.argv) > 1 else 1)
N = int(sys.argv[2]) if len(sys.argv) > 2 else 3000
for cls in ['same', 'imm', 'shift', 'diff', 'scalar', 'misc', 'ext', 'tbl', 'dup', 'ldst', 'core']:
    test(cls, N, 'i')
    if cls in ('same', 'scalar', 'misc'): test(cls, N, 'f')
for k in sorted(stats): print(k, stats[k])
for cls, l in bad.items():
    print('==', cls, len(l))
    for w, why in l[:12]: print(' ', mnem(w), why)
