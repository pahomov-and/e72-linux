#!/usr/bin/env python3
"""Pick probe sites for the e5rt function probes (host tool; the firmware itself is private).

usage: probes.py <code.bin> <base> <module.c> [module.c ...] > probes.txt

A module's functions: call-graph function starts whose body names "<module>.c" (adr, or a literal
pool word = the string address), widened to every function start between the module's first and
last such function. A function is usable when its first 12 (4-byte aligned entry) or 14 bytes are
whole Thumb instructions with no branch and no PC use except "ldr rN,[pc,#imm]" and 32-bit
"bl" (at most 2 of those): the runtime copies them into a trampoline after the firmware code,
turns each pc load into a load from the trampoline's own literal and re-encodes each bl.
Output, one per line: <va> <n bytes copied> <16 hex bytes> <relocs l:off:literal / b:off:target,..|-> <module>
Usage with --range lo hi: every usable function start in [lo, hi) instead of modules."""
import pickle, re, struct, sys
import capstone

def main():
    img, base = sys.argv[1], int(sys.argv[2], 16)
    code = open(img, 'rb').read()
    X = pickle.load(open(img + '.xref', 'rb'))
    starts = sorted(t & ~1 for t in X if t & 1)
    md = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB)
    w32 = lambda a: struct.unpack('<I', code[a - base:a - base + 4])[0]
    nxt = {starts[i]: (starts[i + 1] if i + 1 < len(starts) else starts[i] + 0x400) for i in range(len(starts))}
    if sys.argv[3] == '--range':
        groups = [('range', [f for f in starts if int(sys.argv[4], 16) <= f < int(sys.argv[5], 16)])]
    else:
        groups = []
    for mod in ([] if groups else sys.argv[3:]):
        names = set(base + m.start() for m in re.finditer(re.escape(mod.encode()) + b'\x00', code))
        owned = []
        for f in starts:
            for ins in md.disasm(code[f - base:min(nxt[f], f + 0x2000) - base], f):
                t = None
                if ins.mnemonic == 'adr':
                    t = ((ins.address + 4) & ~3) + int(ins.op_str.split('#')[-1], 16)
                elif ins.mnemonic == 'ldr' and '[pc, #' in ins.op_str:
                    p = ((ins.address + 4) & ~3) + int(ins.op_str.split('#')[-1].rstrip(']'), 16)
                    if base <= p < base + len(code) - 4:
                        t = w32(p)
                if t in names:
                    owned.append(f)
                    break
        if not owned:
            print('# %s: no functions' % mod, file=sys.stderr)
            continue
        groups.append((mod, [f for f in starts if min(owned) <= f <= max(owned)], len(owned)))
    for g in groups:
        mod, cand = g[0], g[1]
        used = 0
        for f in cand:
            need = 12 if f & 3 == 0 else 14
            n, ok, rel = 0, True, []
            for ins in md.disasm(code[f - base:f - base + 20], f):
                if n >= need:
                    break
                m, op = ins.mnemonic, ins.op_str
                if ins.size == 4 and m == 'bl' and n + 4 <= need:
                    rel.append('b:%x:%08x' % (n, int(op.lstrip('#'), 16)))
                    n += 4
                    continue
                if ins.size != 2:
                    ok = False
                    break
                if m == 'ldr' and '[pc, #' in op:
                    p = ((ins.address + 4) & ~3) + int(op.split('#')[-1].rstrip(']'), 16)
                    rel.append('l:%x:%08x' % (n, w32(p)))
                elif m.startswith(('b', 'cb')) or 'pc' in op or m in ('adr', 'pop', 'bx', 'blx', 'it'):
                    ok = False
                    break
                n += 2
            if ok and n == need:
                # a branch anywhere in the function body into the moved bytes (a loop back to the
                # entry region) would land in the redirect: reject (phone 2026-12-04, c6501d06)
                for ins in md.disasm(code[f - base:min(nxt[f], f + 0x2000) - base], f):
                    if ins.mnemonic.startswith(('b', 'cb')) and ins.op_str.startswith('#'):
                        t = int(ins.op_str.split('#')[-1], 16)
                        if f < t < f + n:
                            ok = False
                            break
            if ok and n == need and len(rel) <= 2:
                print('%08x %d %s %s %s' % (f, n, code[f - base:f - base + 16].hex(), ','.join(rel) or '-', mod))
                used += 1
        print('# %s: %d in range, %d usable' % (mod, len(cand), used), file=sys.stderr)

main()
