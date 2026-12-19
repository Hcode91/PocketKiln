# Shinonome 16-dot BDF fonts -> PocketKiln's PC-98 font table:
#   4096 bytes: 256 half-width (JIS X 0201) characters, 8x16, a byte per row
#   then 94*94 JIS X 0208 characters, 16x16, two bytes per row (index (row-0x21)*94 + (col-0x21))
import sys
def read(path):
    glyphs = {}; enc = None; bits = []; inb = False; bbx = None
    for line in open(path, encoding='latin-1'):
        t = line.split()
        if not t: continue
        if t[0] == 'ENCODING': enc = int(t[1])
        elif t[0] == 'BBX': bbx = list(map(int, t[1:5]))
        elif t[0] == 'BITMAP': inb = True; bits = []
        elif t[0] == 'ENDCHAR':
            inb = False
            if enc is not None and enc >= 0: glyphs[enc] = (bbx, bits)
            enc = None
        elif inb: bits.append(int(t[0], 16))
    return glyphs
ank, kan, out = sys.argv[1:4]
a = read(ank); k = read(kan)
buf = bytearray(4096 + 94 * 94 * 32)
for code in range(256):
    g = a.get(code)
    if not g: continue
    (w, h, x, y), bits = g
    top = 16 - 2 - (y + h)          # ascent 14
    for r, v in enumerate(bits):
        rr = top + r
        if 0 <= rr < 16: buf[code * 16 + rr] = v & 0xFF
for code, ((w, h, x, y), bits) in k.items():
    hi, lo = code >> 8, code & 0xFF
    if not (0x21 <= hi <= 0x7E and 0x21 <= lo <= 0x7E): continue
    o = 4096 + ((hi - 0x21) * 94 + (lo - 0x21)) * 32
    top = 16 - 2 - (y + h)
    for r, v in enumerate(bits):
        rr = top + r
        if 0 <= rr < 16: buf[o + rr * 2] = (v >> 8) & 0xFF; buf[o + rr * 2 + 1] = v & 0xFF
open(out, 'wb').write(buf)
print(len(a), len(k), len(buf))
