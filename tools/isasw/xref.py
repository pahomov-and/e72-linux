#!/usr/bin/env python3
"""Call graph of an ISASW code image (host tool; the firmware itself is private).

usage: xref.py <code.bin> [base=0xc6300000] [--size N] -> writes <code.bin>.xref (pickle)
Thumb BL/BLX (ARMv5/6 two-halfword form) at every halfword, ARM BL/BLX at every word.
Thumb targets are stored with bit 0 set, ARM targets without (like the cellular map)."""
import pickle, struct, sys
from collections import defaultdict

def scan(code, base):
    n = len(code)
    hw = struct.unpack('<%dH' % (n // 2), code[:n // 2 * 2])
    calls = defaultdict(list)   # target -> [call sites]
    for i in range(len(hw) - 1):
        a, b = hw[i], hw[i + 1]
        if (a & 0xf800) == 0xf000 and (b & 0xe800) == 0xe800:
            off = ((a & 0x7ff) << 12) | ((b & 0x7ff) << 1)
            if off & 0x400000: off -= 0x800000
            pc = base + 2 * i + 4
            if b & 0x1000:   # BL: thumb
                t = (pc + off) | 1
            else:             # BLX: arm, word aligned
                t = (pc + off) & ~3
            if base <= (t & ~1) < base + n:
                calls[t].append(base + 2 * i)
    w = struct.unpack('<%dI' % (n // 4), code[:n // 4 * 4])
    for i, x in enumerate(w):
        if (x & 0x0f000000) == 0x0b000000 and (x >> 28) == 0xe:   # BL al
            off = (x & 0xffffff) << 2
            if off & 0x2000000: off -= 0x4000000
            t = base + 4 * i + 8 + off
            if base <= t < base + n: calls[t].append(base + 4 * i)
        elif (x >> 25) == 0x7d:   # BLX imm (thumb target)
            off = ((x & 0xffffff) << 2) | ((x >> 23) & 2)
            if off & 0x2000000: off -= 0x4000000
            t = (base + 4 * i + 8 + off) | 1
            if base <= (t & ~1) < base + n: calls[t].append(base + 4 * i)
    return calls

if __name__ == '__main__':
    path = sys.argv[1]
    base = int(sys.argv[2], 0) if len(sys.argv) > 2 and not sys.argv[2].startswith('--') else 0xc6300000
    size = int(sys.argv[sys.argv.index('--size') + 1], 0) if '--size' in sys.argv else None
    code = open(path, 'rb').read()
    if size: code = code[:size]
    calls = scan(code, base)
    pickle.dump(dict(calls), open(path + '.xref', 'wb'))
    top = sorted(calls.items(), key=lambda kv: -len(kv[1]))[:40]
    for t, s in top: print('%08x %5d' % (t, len(s)))
