#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Screenshot of the E72 screen over the USB shell: /dev/fb0 (320x240 XRGB8888) -> PNG.
usage: e72shot.py out.png      (env E72_TTY, default /dev/ttyACM0)"""
import base64, os, re, serial, struct, sys, time, zlib

W, H = 320, 240
s = serial.Serial(os.environ.get('E72_TTY', '/dev/ttyACM0'), 115200, timeout=0.3)
s.write(b'\r'); time.sleep(0.3); s.reset_input_buffer()
s.write(b'stty -echo; echo __B__; head -c %d /dev/fb0 | base64; echo __E__; stty echo\r' % (W * H * 4))
out, end = b'', time.time() + 30
while time.time() < end and b'__E__\r' not in out and b'__E__\n' not in out:
    out += s.read(65536)
txt = out.decode(errors='replace')
body = txt[txt.rindex('__B__') + 5:txt.rindex('__E__')]
d = base64.b64decode(''.join(l.strip() for l in body.splitlines()
                             if re.fullmatch(r'[A-Za-z0-9+/=]+', l.strip())))
if len(d) < W * H * 4:
    sys.exit('short read: %d' % len(d))
rows = b''.join(b'\0' + bytes(c for x in range(W) for c in d[(y * W + x) * 4:(y * W + x) * 4 + 3][::-1])
                for y in range(H))


def chunk(t, b):
    return struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b) & 0xffffffff)


open(sys.argv[1], 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', W, H, 8, 2, 0, 0, 0))
                              + chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b''))
print(sys.argv[1])
