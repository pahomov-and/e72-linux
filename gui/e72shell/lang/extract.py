#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""List the translatable strings of e72shell (host tool).

  lang/extract.py              all strings, one per line, as catalog keys
  lang/extract.py lang/uk.lang the strings that catalog lacks, and its entries no longer used

Picks up: _("...") arguments, and string literals passed to shell_hint, shell_toast,
status_set_title, menu items ("  &Text"), the Settings tables (srow_t / ssec_t labels) and the
Sound test rows, and the Name= of the shortcuts (apps/*.desktop, sdl/games/*.desktop). A leading LV_SYMBOL_* and the '&' hotkey marker are dropped, as tr_label() and
menu_open() do at run time.

"unused" also lists the strings that reach tr() from variables (mobile data and modem states,
battery status, trackpad and CPU modes, menu values like "grid"): those stay in the catalog.
"""
import re, sys, glob, os

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, '..', 'src')

def literal(expr):
    """concatenate the C string literals of an expression ("a" "b" -> ab), skipping LV_SYMBOL_*"""
    parts = re.findall(r'"((?:[^"\\]|\\.)*)"', expr)
    return ''.join(parts)

def norm(s):
    s = s.replace('&', '').strip(' ')
    return s

keys = []
def add(s):
    s = norm(s)
    if s and re.search(r'[A-Za-z]{2}', s) and s not in keys:
        keys.append(s)

for path in sorted(glob.glob(os.path.join(SRC, '**', '*.c'), recursive=True)):
    text = open(path, encoding='utf-8').read()
    text = re.sub(r'/\*.*?\*/', '', text, flags=re.S)
    for m in re.finditer(r'\b_\(\s*((?:"(?:[^"\\]|\\.)*"\s*)+)\)', text):
        add(literal(m.group(1)))
    for fn in ('shell_hint', 'shell_toast', 'status_set_title'):
        for m in re.finditer(fn + r'\(\s*((?:(?:LV_SYMBOL_\w+|"(?:[^"\\]|\\.)*")\s*)+)[,)]', text):
            add(literal(m.group(1)))
        for m in re.finditer(fn + r'\([^;]*?\?\s*((?:LV_SYMBOL_\w+\s*)?"(?:[^"\\]|\\.)*")\s*:\s*((?:LV_SYMBOL_\w+\s*)?"(?:[^"\\]|\\.)*")', text):
            add(literal(m.group(1))); add(literal(m.group(2)))
    for m in re.finditer(r'LV_SYMBOL_\w+\s*"\s+([^"]*&[^"]*)"', text):   # menu items
        add(m.group(1))
    for m in re.finditer(r'\{\s*LV_SYMBOL_\w+\s*,\s*"((?:[^"\\]|\\.)*)"', text):   # Settings tables
        add(m.group(1))
    if path.endswith('sound.c'):
        for m in re.finditer(r'LV_SYMBOL_\w+\s*"\s+([^"]+)"', text):
            add(m.group(1))

def quote(s):
    return '"' + s.replace('\\\\', '\x00').replace('"', '\\"').replace('\x00', '\\\\') + '"'

# shortcut names (home.c translates Name= for display)
for path in sorted(glob.glob(os.path.join(HERE, '..', 'apps', '*.desktop')) +
                   glob.glob(os.path.join(HERE, '..', '..', '..', 'sdl', 'games', '*.desktop'))):
    for line in open(path, encoding='utf-8'):
        if line.startswith('Name='):
            add(line[5:].strip())

if len(sys.argv) > 1:
    have = {}
    for line in open(sys.argv[1], encoding='utf-8'):
        m = re.match(r'\s*"((?:[^"\\]|\\.)*)"\s*=', line)
        if m:
            have[m.group(1)] = True
    print('# missing:')
    for k in keys:
        if k not in have:
            print(quote(k) + ' = ""')
    print('# unused:')
    for k in have:
        if k not in keys and not k.startswith('@'):
            print(quote(k))
else:
    for k in keys:
        print(quote(k))
