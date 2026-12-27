#!/usr/bin/env python3
"""Fail if the three build drivers (makefile, main.sh, install-c.py) disagree.

Each driver hard-codes its own source lists. When a new file was added to only
one of them, the others silently produced a broken `xenlyc` (undefined
reference at link time). This keeps them in lockstep.
"""
import re, sys
from pathlib import Path

def srcs(text):
    return set(re.findall(r'src/[A-Za-z0-9_]+\.c', text))

def block(text, start_pat, end_pat):
    m = re.search(start_pat, text)
    if not m: sys.exit(f"parity check: cannot find {start_pat!r}")
    e = re.search(end_pat, text[m.end():])
    return text[m.end(): m.end() + (e.start() if e else len(text))]

mk = Path("makefile").read_text(encoding="utf-8")
sh = Path("main.sh").read_text(encoding="utf-8")
py = Path("install-c.py").read_text(encoding="utf-8")

def grab(text, name, end):
    m = re.search(r'^' + name + r'\s*=\s*[\[(]?', text, re.M)
    if not m: sys.exit(f"parity check: cannot find {name}")
    e = re.search(end, text[m.end():], re.M)
    return text[m.end(): m.end() + e.start()]

lists = {}
for n in ("INTERP_SRCS", "XENLYC_SRCS"):
    lists[n[:-5]] = (grab(mk, n, r'^\S+_OBJS'), grab(sh, n, r'^\)'), grab(py, n, r'^\]'))
bad = 0
for name, (a, b, c) in lists.items():
    sa, sb, sc = srcs(a), srcs(b), srcs(c)
    if not (sa == sb == sc):
        bad = 1
        print(f"MISMATCH in {name}_SRCS")
        for label, s in (("makefile", sa), ("main.sh", sb), ("install-c.py", sc)):
            print(f"  {label:13} missing: {sorted((sa|sb|sc) - s)}")
    else:
        print(f"ok: {name}_SRCS identical across makefile / main.sh / install-c.py ({len(sa)} files)")
sys.exit(bad)
