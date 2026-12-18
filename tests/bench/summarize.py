#!/usr/bin/env python3
"""Collect raw RESULT/CHECK lines from the benchmark runs into a markdown table.

Raw layout: build/bench/raw/<dir>.txt with one "<prog> RESULT <bench> <ms>" or
"<prog> CHECK <bench> <values...>" line per program output line, where <dir>
is a (A), c2 (clang -O2), c3 (clang -O3) or cn (-O3 native + fp-contract).
"""
import os
import sys

DIRS = [("a", "A"), ("c2", "C -O2"), ("c3", "C -O3"), ("cn", "C -O3 native")]
# programs that emit one CHECK line for several RESULT lines
ALIAS = {
    "arr_fill": "arr", "arr_read": "arr",
    "iarr_fill": "iarr", "iarr_read": "iarr",
    "json_parse": "json", "json_stringify": "json",
}
CDIRS = ("c2", "c3", "cn")


def parse(raw_dir):
    res = {}
    checks = {}
    order = []
    for d, _ in DIRS:
        path = os.path.join(raw_dir, d + ".txt")
        if not os.path.exists(path):
            continue
        with open(path) as f:
            for line in f:
                parts = line.split()
                if len(parts) < 4:
                    continue
                kind, bench = parts[1], parts[2]
                if kind == "RESULT":
                    ms = float(parts[3])
                    cur = res.setdefault(bench, {})
                    if d not in cur or ms < cur[d]:
                        cur[d] = ms
                    if bench not in order:
                        order.append(bench)
                elif kind == "CHECK":
                    checks.setdefault(bench, {})[d] = parts[3:]
    return res, checks, order


def same(a, c, tol=2e-5):
    """Compare CHECK values. The tolerance covers legitimately different float
    results (A contracts mul+add into fma; C -O2/-O3 may not)."""
    if a is None or c is None or len(a) != len(c):
        return False
    for x, y in zip(a, c):
        try:
            fx, fy = float(x), float(y)
        except ValueError:
            if x != y:
                return False
            continue
        if fx == fy:
            continue
        if abs(fx - fy) / max(abs(fx), abs(fy), 1e-12) > tol:
            return False
    return True


def main():
    raw_dir = sys.argv[1] if len(sys.argv) > 1 else "build/bench/raw"
    res, checks, order = parse(raw_dir)

    hdr = ["benchmark", "A (ms)", "C -O2 (ms)", "C -O3 (ms)", "C -O3 native (ms)",
           "A / C-O2", "A / C-O3", "A / C-O3n", "checks"]
    print("| " + " | ".join(hdr) + " |")
    print("|" + "---|" * len(hdr))

    worst = []
    for b in order:
        r = res.get(b, {})
        av = r.get("a")
        cells = [("%.1f" % r[d]) if d in r else "-" for d in CDIRS]
        ratios = []
        for d in CDIRS:
            cv = r.get(d)
            ratios.append(("%.2fx" % (av / cv)) if av and cv else "-")
            if av and cv:
                worst.append((av / cv, b, d))
        ck = checks.get(ALIAS.get(b, b))
        if ck is None:
            verdict = "n/a"
        else:
            present = [c for c in CDIRS if ck.get(c)]
            ok = all(same(ck.get("a"), ck.get(c)) for c in present) if present else False
            verdict = "ok" if ok else "MISMATCH"
        print("| %s | %s | %s | %s | %s | %s | %s | %s | %s |" % (
            b, "%.1f" % av if av else "-", cells[0], cells[1], cells[2],
            ratios[0], ratios[1], ratios[2], verdict))

    worst.sort(reverse=True)
    print()
    print("Worst A/C ratios: " +
          ", ".join("%s %s %.1fx" % (b, d, r) for r, b, d in worst[:6]))
    bad = [b for b in order
           if (c := checks.get(ALIAS.get(b, b))) and c.get("a")
           and not same(c.get("a"), c.get("cn") or c.get("c3"))]
    if bad:
        print("CHECK MISMATCH: " + ", ".join(bad))


if __name__ == "__main__":
    main()
