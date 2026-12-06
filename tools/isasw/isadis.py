#!/usr/bin/env python3
"""Disassemble an ISASW image at a VA (host tool).

usage: dis.py <image.bin> <base> <va> [count=24] [--arm]
Thumb unless --arm or the VA is even and --arm given; prints callee caller-counts
when <image.bin>.xref exists, and literal-pool words for ldr pc-relative."""
import pickle, struct, sys, os
import capstone

def main():
    img, base, va = sys.argv[1], int(sys.argv[2], 16), int(sys.argv[3], 16)
    n = int(sys.argv[4]) if len(sys.argv) > 4 and not sys.argv[4].startswith('--') else 24
    arm = '--arm' in sys.argv
    code = open(img, 'rb').read()
    X = pickle.load(open(img + '.xref', 'rb')) if os.path.exists(img + '.xref') else {}
    md = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_ARM if arm else capstone.CS_MODE_THUMB)
    a = va & ~1
    callers = len(X.get(va | (0 if arm else 1), []))
    print('; %08x  callers=%d' % (va, callers))
    for ins in md.disasm(code[a - base:a - base + n * 4], a, n):
        extra = ''
        if ins.mnemonic in ('bl', 'blx') and ins.op_str.startswith('#'):
            t = int(ins.op_str[1:], 16)
            t2 = t | (0 if (ins.mnemonic == 'blx') != arm else 1) if not arm else t
            c = len(X.get(t | 1, [])) or len(X.get(t, []))
            extra = '   ; -> callers %d' % c
        if 'pc, #' in ins.op_str and ins.mnemonic.startswith('ldr'):
            off = int(ins.op_str.split('#')[-1].rstrip(']'), 16)
            pc = ((ins.address + (8 if arm else 4)) & ~3) + off
            if base <= pc < base + len(code) - 4:
                extra = '   ; =%08x' % struct.unpack('<I', code[pc - base:pc - base + 4])[0]
        print('%08x: %-8s %-30s%s' % (ins.address, ins.mnemonic, ins.op_str, extra))

main()
