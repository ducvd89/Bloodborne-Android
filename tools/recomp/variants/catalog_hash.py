#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Prints the catalog hash of a variant catalog directory (docs/COMPILER.md, "Catalog hash"; the same as
bb-recomp --print-catalog-hash --variants <dir>): FNV-1a 64 over every *.txt by name. usage: catalog_hash.py <dir>
The APK ships it as variants/CATALOG_HASH, so the app can tell a library built from an older catalog."""
import os
import sys

d = sys.argv[1]
h = 0xcbf29ce484222325
for n in sorted(f for f in os.listdir(d) if f.endswith(".txt")):
    with open(os.path.join(d, n), "rb") as f:
        for b in (n.encode(), b"\0", f.read(), b"\0"):
            for c in b:
                h = ((h ^ c) * 0x100000001b3) & 0xffffffffffffffff
print("%016x" % h)
