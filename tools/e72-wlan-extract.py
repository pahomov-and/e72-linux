#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""WL1251 firmware + NVS from an E72 RAM dump (e72dump), any Symbian fw version.

usage: python3 -I e72-wlan-extract.py e72ram.bin [--out DIR]
       -> DIR/ti-connectivity/wl1251-fw.bin, wl1251-nvs.bin   (default DIR = ../private/fw, outside the repo)

Generalises ext/nokia-e72-linux/tools/wlan/extract_fw_nvs.py, which only knows the
fw 091.004 layout (firmware at chunk offset 0x42f8). On fw 091.003 the same 56-page
heap chunk (VA 0x00600000) holds the firmware at 0x45d8, so the fixed offset fails.
Here:
  1. L2 candidates = L1 entry index 6 (offset 0x18) of every 4 KB-aligned table. Upstream steps
     16 KB; on 091.003 the process L1 is only 8 KB-aligned (entry at P:0x1313e018), so it is missed;
  2. firmware = rolling CRC32 over the reconstructed chunk until CRC == 0x38a5a30d (200460 B);
  3. NVS = 729-byte record whose bytes 0x19..0x1b are 02 6d 54 (wl1251_check_nvs_mac()).
Output is Nokia/TI property and the NVS has the phone's WLAN MAC: keep private.
"""
import argparse, mmap, os, struct, zlib

BASE = 0x10000000
FW_LEN, FW_CRC = 200460, 0x38a5a30d
NVS_LEN = 729
PAGES = 56

ap = argparse.ArgumentParser()
ap.add_argument('dump')
ap.add_argument('--out', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'private', 'fw'))
a = ap.parse_args()
f = open(a.dump, 'rb'); M = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ); SIZE = len(M)

T = []
for i in range(256):
    c = i
    for _ in range(8):
        c = (0xedb88320 ^ (c >> 1)) if c & 1 else c >> 1
    T.append(c)
def raw(s): return zlib.crc32(s, 0xffffffff) ^ 0xffffffff         # CRC register, zero init, no xorout
OUT = [raw(bytes([b]) + b'\0' * FW_LEN) for b in range(256)]       # weight of the byte leaving the window
TARGET = FW_CRC ^ zlib.crc32(b'\0' * FW_LEN)

def chunk(l2):
    if l2 < BASE or l2 - BASE + 4 * PAGES > SIZE:
        return None
    out = []
    for j in range(PAGES):
        e = struct.unpack_from('<I', M, l2 - BASE + 4 * j)[0]
        pa = e & 0xfffff000
        if not e & 2 or pa < BASE or pa - BASE + 0x1000 > SIZE:
            return None
        out.append(M[pa - BASE:pa - BASE + 0x1000])
    return b''.join(out)

def find_fw(buf):
    r = raw(buf[:FW_LEN])
    if r == TARGET:
        return 0
    for i in range(len(buf) - FW_LEN):
        r = ((r >> 8) ^ T[(r ^ buf[i + FW_LEN]) & 0xff]) ^ OUT[buf[i]]
        if r == TARGET:
            return i + 1
    return None

found = None
for off in range(0x18, SIZE - 4, 0x1000):   # user L1 (TTBR0) is 8 KB-aligned on 091.003, not 16 KB
    d = struct.unpack_from('<I', M, off)[0]
    if d & 3 != 1:
        continue
    buf = chunk(d & ~0x3ff)
    if buf is None or b'Rev 4.0.4' not in buf:      # cheap prefilter before the CRC scan
        continue
    fw = find_fw(buf)
    if fw is not None:
        found = (d & ~0x3ff, buf, fw)
        break
if found is None:
    raise SystemExit('firmware not found')
l2, buf, fw = found
assert zlib.crc32(buf[fw:fw + FW_LEN]) == FW_CRC

nvs = None
i = buf.find(b'\x02\x6d\x54')
while i >= 0:
    s = i - 0x19
    if s >= 0 and s + NVS_LEN <= len(buf) and not (fw <= s < fw + FW_LEN):
        nvs = s
        break
    i = buf.find(b'\x02\x6d\x54', i + 1)
if nvs is None:
    raise SystemExit('firmware found, NVS not found')
mac = buf[nvs + 0x1c:nvs + 0x22][::-1]

d = os.path.join(a.out, 'ti-connectivity')
os.makedirs(d, exist_ok=True)
open(os.path.join(d, 'wl1251-fw.bin'), 'wb').write(buf[fw:fw + FW_LEN])
open(os.path.join(d, 'wl1251-nvs.bin'), 'wb').write(buf[nvs:nvs + NVS_LEN] + b'\0' * 3)
print('L2 %#x: firmware at chunk offset %#x (CRC ok), NVS at %#x, MAC %s -> %s'
      % (l2, fw, nvs, ':'.join('%02x' % x for x in mac), d))
