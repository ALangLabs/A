#!/usr/bin/env python3
"""List every place the MLIR emitter lowers a *map read*, with the licence that
lets it run.

A hoisted read is unsound even when the site that was changed is correct: the
pre-header hoists `d->scap`, `d->slots` and `d->pairs` out of a loop, and every
path that can rehash, free or rebind that map inside the loop invalidates them.
The licence is `dictHoistStmt` — a scan that disqualifies any loop body that
mentions the binding anywhere other than as the receiver of an `m[...]` read —
so this script enumerates the sites and prints, for each, the guard and the
licence function it sits behind. It is a reviewer's inventory, not a proof: a
site can match a guard that tests something else, and `--check` only catches a
site with no guard nearby.

Usage:
    python3 tooling/check/dict_read_sites.py            # print the table
    python3 tooling/check/dict_read_sites.py --check    # exit 1 if a read site
                                                        # has no guard nearby
"""

import re
import sys
from pathlib import Path

EMITTER = Path("src/astra/frontend/mlir/mlir_emit_ad.cpp")

# Every symbol a map-read site may call. A new map-read path must be added
# here, which is the point: the list is the enumeration.
READ_SYMBOLS = (
    "a_dict_at",
    "a_dict_at_i64",
    "a_dict_at_f64",
    "a_getitem",       # the slow side of every guarded read
    "a_dict_hash",     # the emitted probe
    "a_dict_key_eq",
    "a_dict_val_i64",
    "a_len",
)

# The fused `for x in m.values()/m.keys()` walk does not go through a read
# symbol: it loads `d->pairs[i]` directly. Its licence is the ADict::ver
# compare emitted in the same loop, so it is listed here by hand and checked
# mechanically below (the emitter function must contain both the ver address
# load and the a_dict_iter_modified panic).
LAZY_FN = "void emitLazyDictLoop("
LAZY_GUARD_MARKERS = ("llvm.ptrtoint", "a_dict_iter_modified")

GUARD = re.compile(
    r"icmp|llvm\.and|cond_br|lookupDictHoist|dictHoistStmt|isPtrAval|scap|"
    r"type ==|hashed|h\.ok|->type|noEscapeLocal_"
)


def main(argv: list[str]) -> int:
    check = "--check" in argv
    src = EMITTER.read_text().splitlines()

    sites = []
    for i, line in enumerate(src):
        for sym in READ_SYMBOLS:
            if f'"{sym}"' in line and ("callI64" in line or "callF64" in line):
                sites.append((i + 1, sym, line.strip()))
                break

    # The hoisted probe's own sites carry the loop licence rather than a
    # per-get guard: they are emitted only under lookupDictHoist(), which is
    # fed by the dictHoistStmt scan. Name that explicitly so a reviewer sees
    # which reads ride the pre-header and which are guarded per access.
    hoist_start = next(
        (i + 1 for i, l in enumerate(src) if "std::string emitHoistedProbe" in l), -1)
    hoist_end = len(src)
    if hoist_start > 0:
        for i in range(hoist_start, len(src)):
            if src[i].startswith("  static bool isNDArrayName"):
                hoist_end = i + 1
                break

    unguarded = []
    width = max((len(s) for _, s, _ in sites), default=0)
    for lineno, sym, _ in sites:
        if hoist_start <= lineno <= hoist_end:
            guard = "HOISTED: dictHoistStmt scan + %hok flag (lookupDictHoist)"
        else:
            guard = None
            for back in range(1, 41):
                if lineno - back < 0:
                    break
                text = src[lineno - back - 1]
                if GUARD.search(text):
                    guard = text.strip()
                    break
            if guard is None:
                unguarded.append((lineno, sym))
                guard = "*** NO GUARD WITHIN 40 LINES ***"
        print(f"{lineno:6d}  {sym:<{width}}  {guard[:120]}")

    lazy_ok = True
    text = "\n".join(src)
    if LAZY_FN in text:
        body = text.split(LAZY_FN, 1)[1]
        for stop in ("\n  void ", "\n  static ", "\n  std::string "):
            idx = body.find(stop)
            if idx > 0:
                body = body[:idx]
        missing = [m for m in LAZY_GUARD_MARKERS if m not in body]
        print(
            "lazy iteration  emitLazyDictLoop  "
            + (
                "GUARDED: ADict::ver compare + a_dict_iter_modified"
                if not missing
                else "*** MISSING GUARD: " + ", ".join(missing) + " ***"
            )
        )
        lazy_ok = not missing
    else:
        print("lazy iteration  emitLazyDictLoop  *** NOT FOUND ***")
        lazy_ok = False

    hoisted = sum(1 for l, _, _ in sites if hoist_start <= l <= hoist_end)
    print(f"\n{len(sites)} map-read sites ({hoisted} in the hoisted probe); "
          f"{len(unguarded)} without a nearby guard")
    if check and unguarded:
        for lineno, sym in unguarded:
            print(f"unguarded: {EMITTER}:{lineno} {sym}")
        return 1
    if check and not lazy_ok:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
