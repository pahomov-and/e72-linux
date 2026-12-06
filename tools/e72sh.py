#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run shell commands on the E72 Linux USB serial shell and print output.
usage: e72sh.py 'cmd1' ['cmd2' ...]   (env E72_TTY, E72_TIMEOUT)"""
import os, sys, time, serial

TTY = os.environ.get("E72_TTY", "/dev/ttyACM0")
TMO = float(os.environ.get("E72_TIMEOUT", "20"))
MARK = "__E72_DONE__"

s = serial.Serial(TTY, 115200, timeout=0.2)
s.reset_input_buffer()
s.write(b"\n"); time.sleep(0.5); s.read(65536)

def run(cmd):
    s.write((cmd + f"; echo {MARK}$?\n").encode())
    buf = b""; t0 = time.time()
    while time.time() - t0 < TMO:
        buf += s.read(65536)
        txt = buf.decode("utf-8", "replace")
        i = txt.rfind(MARK)
        # skip the echoed command line itself (MARK followed by "$?")
        if i >= 0 and not txt[i + len(MARK):].startswith("$?"):
            rc = txt[i + len(MARK):].split()[0] if txt[i + len(MARK):].split() else "?"
            body = txt[:i]
            lines = body.replace("\r", "").split("\n")
            if lines and MARK in lines[0]:
                lines = lines[1:]
            return "\n".join(lines).rstrip(), rc
    return buf.decode("utf-8", "replace") + "\n[TIMEOUT]", "T"

for c in sys.argv[1:]:
    out, rc = run(c)
    print(f"### {c}   [rc={rc}]\n{out}\n")
