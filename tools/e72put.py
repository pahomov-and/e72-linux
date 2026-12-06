#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Copy a file to the E72 over the USB serial shell, fast: raw binary, no base64.

usage: e72put.py <local file> <path on the phone>      (env E72_TTY, default /dev/ttyACM0)

The phone side runs `stty raw -echo; head -c N > path`, so the tty passes every byte
untouched and BusyBox head stops after exactly N bytes; then md5 is compared.
(upstream tools/put.py feeds base64 through a shell here-doc: fine for a few KB,
but ash crawls on large here-docs — hundreds of KB take many minutes.)
"""
import hashlib, os, serial, sys, time

src, dst = sys.argv[1], sys.argv[2]
data = open(src, 'rb').read()
s = serial.Serial(os.environ.get('E72_TTY', '/dev/ttyACM0'), 115200, timeout=0.3)

def rd(t):
    end = time.time() + t; out = b''
    while time.time() < end:
        d = s.read(65536)
        if d:
            out += d; end = max(end, time.time() + 0.5)
    return out.decode(errors='replace')

s.write(b'\r'); rd(0.5)
mode = '%o' % (os.stat(src).st_mode & 0o777)   # keep the exec bit (mv replaces the file)
s.write(('stty raw -echo; head -c %d > %s.part; stty sane; chmod %s %s.part; mv %s.part %s; md5sum %s\r'
         % (len(data), dst, mode, dst, dst, dst, dst)).encode())
time.sleep(0.7); s.reset_input_buffer()
t0 = time.time()
for i in range(0, len(data), 16384):
    s.write(data[i:i + 16384]); s.flush()
    sys.stderr.write('\r%d / %d KB' % ((i + 16384) // 1024 if i + 16384 < len(data) else len(data) // 1024, len(data) // 1024))
dt = time.time() - t0
want = hashlib.md5(data).hexdigest()
r, end = '', time.time() + 15 + len(data) / 2e6   # md5sum on the phone: ~2+ MB/s
while time.time() < end and want not in r and 'md5sum:' not in r:
    r += s.read(65536).decode(errors='replace')
ok = want in r
print('\n%d bytes in %.1f s (%.0f KB/s), md5 %s' % (len(data), dt, len(data) / 1024 / max(dt, 0.01),
      'ok' if ok else 'MISMATCH: ' + r[-300:]))
sys.exit(0 if ok else 1)
