#!/usr/bin/env python3
"""Resolve pc-sampler output into a flat self-time profile.

    python3 tests/bench/tools/prof.py /tmp/prof.txt [--top 25]

Symbols come from `nm` (static symbols included, so the statically linked A
runtime shows up by name); dynamic libraries fall back to `nm -D`.
"""
import argparse
import bisect
import collections
import os
import subprocess


def load_syms(path):
    out = []
    txt = ""
    for flags in (["-C", "--defined-only"], ["-C", "-D", "--defined-only"]):
        try:
            txt = subprocess.run(["nm"] + flags + [path], capture_output=True, text=True,
                                 check=True).stdout
        except Exception:
            continue
        if txt.strip():
            break
    for line in txt.splitlines():
        parts = line.split(maxsplit=2)
        if len(parts) < 3:
            continue
        try:
            addr = int(parts[0], 16)
        except ValueError:
            continue
        kind = parts[1]
        if kind.lower() not in ("t", "w", "v"):  # text/weak ifunc? keep t and w
            continue
        out.append((addr, parts[2]))
    out.sort()
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("profile")
    ap.add_argument("--top", type=int, default=25)
    a = ap.parse_args()

    maps = []  # (start, end, base_bias, path)
    pcs = []
    with open(a.profile) as f:
        for line in f:
            if line.startswith("MAP "):
                _, s, e, off, path = line.split(maxsplit=4)
                start, end, off = int(s, 16), int(e, 16), int(off, 16)
                # file offset of the mapping: symbols are absolute = addr - start + off
                maps.append((start, end, off, path.strip()))
            elif line.startswith("S "):
                pcs.append(int(line[2:], 16))

    sym_cache = {}
    counts = collections.Counter()
    total = 0
    for pc in pcs:
        total += 1
        hit = None
        for start, end, off, path in maps:
            if start <= pc < end:
                hit = (pc - start + off, path)
                break
        if hit is None:
            counts["<unmapped>"] += 1
            continue
        addr, path = hit
        if path not in sym_cache:
            sym_cache[path] = load_syms(path)
        syms = sym_cache[path]
        if not syms:
            counts["<%s>" % os.path.basename(path)] += 1
            continue
        addrs = [s[0] for s in syms]
        i = bisect.bisect_right(addrs, addr) - 1
        if i < 0:
            counts["<%s+%#x>" % (os.path.basename(path), addr)] += 1
            continue
        counts[syms[i][1]] += 1

    print("%d samples" % total)
    print("%-6s %-8s %s" % ("self%", "samples", "function"))
    for name, n in counts.most_common(a.top):
        print("%-6.1f %-8d %s" % (100.0 * n / max(total, 1), n, name))


if __name__ == "__main__":
    main()
