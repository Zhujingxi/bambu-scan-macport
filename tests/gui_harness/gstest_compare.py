#!/usr/bin/env python3
"""Compares gstest.exe images from two runs (e.g. zink and llvmpipe): python3 gstest_compare.py <dirA> <dirB>.
Rasterisation rules differ slightly between drivers, so a pixel only counts as different if a channel
differs by more than 8, and a test fails if more than 0.5% of pixels (mostly edges) do."""
import pathlib
import sys

a, b = map(pathlib.Path, sys.argv[1:3])
failed = 0
for fa in sorted(a.glob("gstest_*.rgba")):
    pa, pb = fa.read_bytes(), (b / fa.name).read_bytes()
    diff = sum(any(abs(pa[i + c] - pb[i + c]) > 8 for c in range(3)) for i in range(0, len(pa), 4))
    bad = diff > len(pa) // 4 // 200
    failed += bad
    print(f"{fa.stem[7:]:<10} {diff:6d} differing pixels {'FAIL' if bad else 'ok'}")
sys.exit(1 if failed else 0)
