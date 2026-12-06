#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""BDF (ISO10646 encoded, fixed width) -> PSF2 with a unicode table, for the
e72shell terminal. Used for the X11 misc-fixed 5x8 / 6x10 (public domain).

usage: bdf2psf.py in.bdf out.psf
"""
import struct, sys

src, dst = sys.argv[1], sys.argv[2]
W = H = XO = YO = 0
glyphs = []          # (codepoint, rows as ints, left-aligned in W bits)
cur = None
with open(src, encoding='latin-1') as f:
    for line in f:
        p = line.split()
        if not p:
            continue
        k = p[0]
        if k == 'FONTBOUNDINGBOX':
            W, H, XO, YO = map(int, p[1:5])
        elif k == 'STARTCHAR':
            cur = {'enc': -1, 'bbx': None, 'bits': [], 'in': False}
        elif k == 'ENCODING' and cur is not None:
            cur['enc'] = int(p[1])
        elif k == 'BBX' and cur is not None:
            cur['bbx'] = tuple(map(int, p[1:5]))
        elif k == 'BITMAP' and cur is not None:
            cur['in'] = True
        elif k == 'ENDCHAR' and cur is not None:
            enc, (gw, gh, gx, gy) = cur['enc'], cur['bbx']
            if 0 <= enc < 0x10000:
                stride = (W + 7) // 8
                rows = [0] * H
                ascent = H + YO                 # baseline, rows from the top
                top = ascent - (gh + gy)
                nbytes = (gw + 7) // 8
                for i, hx in enumerate(cur['bits']):
                    y = top + i
                    if not 0 <= y < H:
                        continue
                    v = int(hx, 16) >> (nbytes * 8 - gw)       # the gw glyph bits
                    shift = stride * 8 - (gx - XO) - gw        # place at x = gx - XO
                    rows[y] |= (v << shift) if shift >= 0 else (v >> -shift)
                glyphs.append((enc, rows))
            cur = None
        elif cur is not None and cur['in']:
            cur['bits'].append(k)

glyphs.sort()
stride = (W + 7) // 8
data = b''.join(b''.join(r.to_bytes(stride, 'big') for r in rows) for _, rows in glyphs)
table = b''.join(chr(cp).encode('utf-8', 'surrogatepass') + b'\xff' for cp, _ in glyphs)
hdr = struct.pack('<IIIIIIII', 0x864ab572, 0, 32, 1, len(glyphs), stride * H, H, W)
open(dst, 'wb').write(hdr + data + table)
print('%s: %dx%d, %d glyphs, %d bytes' % (dst, W, H, len(glyphs), 32 + len(data) + len(table)))
